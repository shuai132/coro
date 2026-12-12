/// config debug
#define CORO_DEBUG_PROMISE_LEAK

#include <any>
#include <array>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include "alloc_hook.hpp"
#include "assert_def.h"
#include "coro.hpp"
#include "log.h"
#include "utils.hpp"

using namespace coro;

async<void> read_inherited_local(coro_local<int>& key) {
  ASSERT(co_await key.has());
  ASSERT((co_await key.get_optional()) == 42);
  co_await key.erase();
  ASSERT((co_await key.get()) == 42);
  auto* borrowed = co_await key.get_ptr();
  ASSERT(borrowed && *borrowed == 42);
  *borrowed = 43;
}

async<void> forward_inherited_local(async<void>& child) {
  co_await child;
}

async<void> await_read_only_local_chain(coro_local<int>& key, async<void>& child) {
  co_await key.set(42);
  {
    test_alloc_hook::scoped_guard guard;
    test_alloc_hook::current.count_enabled = true;
    co_await child;
    ASSERT(test_alloc_hook::current.count == 0);
  }
  ASSERT((co_await key.get()) == 43);
}

void test_read_only_local_inheritance() {
  coro_local<int> key;
  {
    auto leaf = read_inherited_local(key);
    auto middle = forward_inherited_local(leaf);
    auto parent = await_read_only_local_chain(key, middle);
    parent.current_coro_handle_.resume();
    ASSERT(parent.current_coro_handle_.done());
    parent.await_resume();
  }
  check_coro_leak();
}

async<void> override_inherited_local(coro_local<int>& key, bool explicit_layer) {
  co_await key.erase();
  ASSERT((co_await key.get()) == 42);
  if (explicit_layer) {
    co_await inherit_coro_local();
    co_await key.erase();
    ASSERT((co_await key.get()) == 42);
  }
  co_await key.set(17);
  ASSERT((co_await key.get()) == 17);
  co_await key.erase();
  ASSERT((co_await key.get()) == 42);
  co_await key.set(23);
}

#ifndef CORO_DISABLE_EXCEPTION
async<void> retry_lazy_local_override(coro_local<int>& key) {
  {
    test_alloc_hook::scoped_guard guard;
    test_alloc_hook::current.fail_enabled = true;
    bool caught = false;
    try {
      co_await key.set(17);
    } catch (const std::bad_alloc&) {
      caught = true;
    }
    ASSERT(caught && !test_alloc_hook::current.fail_enabled);
  }
  ASSERT((co_await key.get()) == 42);
  co_await key.erase();
  ASSERT((co_await key.get()) == 42);
  co_await key.set(23);
  ASSERT((co_await key.get()) == 23);
}
#endif

async<void> test_lazy_local_overrides() {
  coro_local<int> key;
  co_await key.set(42);
  for (bool explicit_layer : {false, true}) {
    co_await override_inherited_local(key, explicit_layer);
    ASSERT((co_await key.get()) == 42);
  }
#ifndef CORO_DISABLE_EXCEPTION
  co_await retry_lazy_local_override(key);
  ASSERT((co_await key.get()) == 42);
#endif
}

async<void> borrow_local_resource(coro_local<std::shared_ptr<int>>& key) {
  auto* resource = co_await key.get_ptr();
  ASSERT(resource && **resource == 42);
}

using read_only_local_children = std::array<std::optional<async<void>>, 2>;

async<void> retain_read_only_children(coro_local<std::shared_ptr<int>>& key, read_only_local_children& children, std::weak_ptr<int>& resource) {
  co_await key.set(std::make_shared<int>(42));
  resource = *(co_await key.get_ptr());
  for (auto& child : children) {
    child.emplace(borrow_local_resource(key));
    co_await *child;
  }
}

void test_read_only_local_lifetime([[maybe_unused]] bool concurrent_release) {
  coro_local<std::shared_ptr<int>> key;
  read_only_local_children children;
  std::weak_ptr<int> resource;
  {
    auto parent = retain_read_only_children(key, children, resource);
    parent.current_coro_handle_.resume();
    ASSERT(parent.current_coro_handle_.done());
    parent.await_resume();
  }
  ASSERT(!resource.expired());
#ifndef CORO_SINGLE_THREAD
  if (concurrent_release) {
    std::atomic<bool> release{false};
    std::array<std::thread, 2> workers;
    for (size_t index = 0; index < workers.size(); ++index) {
      workers[index] = std::thread([&, index] {
        while (!release.load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }
        children[index].reset();
      });
    }
    release.store(true, std::memory_order_release);
    for (auto& worker : workers) {
      worker.join();
    }
  } else
#endif
  {
    children.front().reset();
    ASSERT(!resource.expired());
    children.back().reset();
  }
  ASSERT(resource.expired());
  check_coro_leak();
}

// Define global coro_local keys for testing
static coro_local<int> int_storage;
static coro_local<std::string> string_storage;
static coro_local<double> double_storage;

struct local_cleanup_state {
  std::weak_ptr<int> inherited_resource;
  bool checking = false;
  bool ancestor_expired_during_cleanup = false;
  int checked_destructors = 0;
};

struct local_cleanup_observer {
  local_cleanup_state* state;
  std::weak_ptr<int> inherited_resource;

  ~local_cleanup_observer() {
    if (state->checking) {
      state->ancestor_expired_during_cleanup |= inherited_resource.expired();
      ++state->checked_destructors;
    }
  }
};

async<void> local_cleanup_child(coro_local<std::shared_ptr<int>>& resource, coro_local<local_cleanup_observer>& observer,
                                local_cleanup_state& state) {
  auto* inherited = co_await resource.get_ptr();
  ASSERT(inherited && *inherited && **inherited == 42);
  state.inherited_resource = *inherited;
  co_await observer.set(local_cleanup_observer{&state, *inherited});
}

async<void> local_cleanup_parent(async<void>& child, coro_local<std::shared_ptr<int>>& resource, coro_local<local_cleanup_observer>& observer,
                                 local_cleanup_state& state, bool initialize) {
  if (initialize) {
    auto inherited = std::make_shared<int>(42);
    state.inherited_resource = inherited;
    co_await resource.set(std::move(inherited));
  } else {
    co_await observer.set(local_cleanup_observer{&state, state.inherited_resource});
  }
  co_await child;
}

void test_inherited_local_cleanup(int depth, bool release_parents_first, int retained_parent = 0) {
  coro_local<std::shared_ptr<int>> resource;
  coro_local<local_cleanup_observer> observer;
  local_cleanup_state state;
  std::vector<std::optional<async<void>>> tasks;
  tasks.reserve(static_cast<size_t>(depth) + 1);
  tasks.emplace_back(local_cleanup_child(resource, observer, state));
  for (int i = 1; i <= depth; ++i) {
    tasks.emplace_back(local_cleanup_parent(*tasks.back(), resource, observer, state, i == depth));
  }
  tasks.back()->current_coro_handle_.resume();
  for (const auto& task : tasks) {
    ASSERT(task->current_coro_handle_.done());
  }
  auto release_parents = [&] {
    for (int i = depth; i > 0; --i) {
      if (i != retained_parent) {
        tasks[static_cast<size_t>(i)].reset();
      }
    }
  };
  if (release_parents_first) {
    release_parents();
  }
  ASSERT(!state.inherited_resource.expired());
  state.checking = true;
  tasks.front().reset();
  ASSERT(state.checked_destructors == (release_parents_first ? (retained_parent ? retained_parent : depth) : 1));
  ASSERT(!state.ancestor_expired_during_cleanup);
  release_parents();
  if (retained_parent) {
    ASSERT(!state.inherited_resource.expired());
    tasks[static_cast<size_t>(retained_parent)].reset();
  }
  ASSERT(state.checked_destructors == depth);
  ASSERT(!state.ancestor_expired_during_cleanup);
  ASSERT(state.inherited_resource.expired());
  check_coro_leak();
}

using local_cleanup_children = std::array<std::optional<async<void>>, 2>;

async<void> local_cleanup_shared_parent(local_cleanup_children& children, coro_local<std::shared_ptr<int>>& resource,
                                        coro_local<local_cleanup_observer>& observer, std::array<local_cleanup_state, 2>& states) {
  co_await resource.set(std::make_shared<int>(42));
  for (size_t index = 0; index < children.size(); ++index) {
    children[index].emplace(local_cleanup_child(resource, observer, states[index]));
    co_await *children[index];
  }
}

void test_shared_inherited_local_cleanup() {
  coro_local<std::shared_ptr<int>> resource;
  coro_local<local_cleanup_observer> observer;
  std::array<local_cleanup_state, 2> states;
  local_cleanup_children children;
  {
    auto parent = local_cleanup_shared_parent(children, resource, observer, states);
    parent.current_coro_handle_.resume();
    ASSERT(parent.current_coro_handle_.done());
    parent.await_resume();
  }
  for (const auto& child : children) {
    ASSERT(child->current_coro_handle_.done());
  }
  for (auto& state : states) {
    ASSERT(!state.inherited_resource.expired());
    state.checking = true;
  }
#ifdef CORO_SINGLE_THREAD
  for (auto& child : children) {
    child.reset();
  }
#else
  std::atomic<bool> release{false};
  std::array<std::thread, 2> workers;
  for (size_t index = 0; index < workers.size(); ++index) {
    workers[index] = std::thread([&, index] {
      while (!release.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      children[index].reset();
    });
  }
  release.store(true, std::memory_order_release);
  for (auto& worker : workers) {
    worker.join();
  }
#endif
  for (const auto& state : states) {
    ASSERT(state.checked_destructors == 1);
    ASSERT(!state.ancestor_expired_during_cleanup);
    ASSERT(state.inherited_resource.expired());
  }
  check_coro_leak();
}

async<void> check_distinct_local_keys(coro_local<int>& number, coro_local<std::string>& text) {
  co_await number.set(42);
  co_await text.set("independent");
  ASSERT((co_await number.get()) == 42);
  ASSERT((co_await text.get()) == "independent");
  co_await number.erase();
  ASSERT(!(co_await number.has()));
  ASSERT(co_await text.has());
  ASSERT((co_await text.get()) == "independent");
}

async<void> coro_local_key_identity_test() {
  static std::tuple<coro_local<int>, coro_local<std::string>> tuple_keys;
  co_await check_distinct_local_keys(std::get<0>(tuple_keys), std::get<1>(tuple_keys));

  struct packed_keys {
    [[no_unique_address]] coro_local<int> number;
    [[no_unique_address]] coro_local<std::string> text;
  };
  static packed_keys packed;
  co_await check_distinct_local_keys(packed.number, packed.text);
}

async<void> coro_local_any_child(coro_local<std::any>& storage) {
  auto inherited = co_await storage.get();
  auto* value = std::any_cast<int>(&inherited);
  ASSERT(value && *value == 42);
  co_await storage.set(std::any{std::string("child")});
  auto child = co_await storage.get_optional();
  ASSERT(child);
  auto* text = std::any_cast<std::string>(&*child);
  ASSERT(text && *text == "child");
}

async<void> coro_local_erased_type_test() {
  static coro_local<std::any> storage;
  ASSERT(!(co_await storage.has()));
  co_await storage.set(std::any{42});
  ASSERT(co_await storage.has());
  auto* stored = co_await storage.get_ptr();
  ASSERT(stored);
  auto* value = std::any_cast<int>(stored);
  ASSERT(value && *value == 42);
  co_await coro_local_any_child(storage);
  auto parent = co_await storage.get();
  value = std::any_cast<int>(&parent);
  ASSERT(value && *value == 42);

  co_await storage.set(std::any{});
  ASSERT(co_await storage.has());
  auto empty = co_await storage.get_optional();
  ASSERT(empty && !empty->has_value());
  co_await storage.erase();
  ASSERT(!(co_await storage.get_optional()));

  auto resource = std::make_shared<int>(7);
  co_await storage.set(std::any{resource});
  ASSERT(resource.use_count() == 2);
  co_await storage.erase();
  ASSERT(resource.use_count() == 1);

  // Constructor tags are values here, not instructions to construct another any payload.
  static coro_local<std::in_place_type_t<int>> tag_storage;
  co_await tag_storage.set(std::in_place_type<int>);
  ASSERT((co_await tag_storage.get_ptr()) != nullptr);
  ASSERT(co_await tag_storage.get_optional());
}

void test_deep_local_storage_lookup_and_cleanup() {
  // Build the deep chain directly: GCC sanitizer instrumentation can prevent tail
  // calls during coroutine transfers, overflowing the stack before cleanup starts.
  using storage_map = detail::coro_local_map;
  std::vector<detail::shared_ptr<storage_map>> maps;
  constexpr int depth = 200000;
  local_cleanup_state state;
  maps.reserve(depth);
  maps.push_back(detail::make_shared<storage_map>());
  int key = 0;
  int missing_key = 0;
  int resource_key = 0;
  int observer_key = 0;
  maps.front()->set<int>(&key, 42);
  auto resource = std::make_shared<int>(42);
  state.inherited_resource = resource;
  maps.front()->set<std::shared_ptr<int>>(&resource_key, std::move(resource));
  for (int index = 1; index < depth; ++index) {
    auto map = detail::make_shared<storage_map>();
    map->parent = maps.back();
    map->set<local_cleanup_observer>(&observer_key, local_cleanup_observer{&state, state.inherited_resource});
    maps.push_back(std::move(map));
  }
  auto* value = maps.back()->find<int>(&key);
  ASSERT(value && *value == 42);
  ASSERT(!maps.back()->find<int>(&missing_key));
  ASSERT(maps.back()->contains(&key));
  ASSERT(!maps.back()->contains(&missing_key));
  // Drop ancestor owners first so the leaf must release the entire inherited chain.
  for (int index = 0; index < depth - 1; ++index) {
    maps[static_cast<size_t>(index)] = {};
  }
  ASSERT(!state.inherited_resource.expired());
  state.checking = true;
  maps.back() = {};
  ASSERT(state.checked_destructors == depth - 1);
  ASSERT(!state.ancestor_expired_during_cleanup);
  ASSERT(state.inherited_resource.expired());
}

// Basic CRUD: default value, has, get_ptr, overwrite, erase
async<void> coro_local_crud_test() {
  LOG("=== CRUD Local Storage Test ===");

  ASSERT(!(co_await int_storage.has()));
  ASSERT((co_await int_storage.get()) == 0);
  ASSERT((co_await int_storage.get_ptr()) == nullptr);

  for (int i = 1; i <= 5; ++i) {
    co_await int_storage.set(i * 10);
    ASSERT(co_await int_storage.has());
    ASSERT((co_await int_storage.get()) == i * 10);
    int* ptr = co_await int_storage.get_ptr();
    ASSERT(ptr != nullptr && *ptr == i * 10);
  }

  co_await int_storage.erase();
  ASSERT(!(co_await int_storage.has()));
  ASSERT((co_await int_storage.get()) == 0);
  ASSERT((co_await int_storage.get_ptr()) == nullptr);

  LOG("CRUD test: OK");
  co_return;
}

// Reusing a single get_optional() awaiter across set/erase transitions
async<void> coro_local_optional_test() {
  LOG("=== Optional Local Storage Test ===");

  auto getting = double_storage.get_optional();
  auto opt = co_await getting;
  ASSERT(!opt.has_value());

  co_await double_storage.set(3.14);
  opt = co_await getting;
  ASSERT(opt.has_value() && opt.value() == 3.14);

  co_await double_storage.erase();
  opt = co_await getting;
  ASSERT(!opt.has_value());

  co_await double_storage.set(2.71);
  opt = co_await getting;
  ASSERT(opt.has_value() && opt.value() == 2.71);

  LOG("Optional test: OK");
  co_return;
}

// String storage
async<void> coro_local_string_test() {
  LOG("=== String Local Storage Test ===");

  co_await string_storage.set("Hello, Coroutine!");
  ASSERT((co_await string_storage.get()) == "Hello, Coroutine!");

  co_await string_storage.set("Updated!");
  ASSERT((co_await string_storage.get()) == "Updated!");

  LOG("String test: OK");
  co_return;
}

// Deep nesting inheritance and copy-on-write shadowing
async<void> coro_local_deep_nesting_test() {
  LOG("=== Deep Nesting Local Storage Test ===");

  static coro_local<int> depth_storage;

  co_await depth_storage.set(0);

  auto nested_coro = [](int depth) -> async<int> {
    auto nested_coro_impl = [](auto& self, int d) -> async<int> {
      int current = co_await depth_storage.get();
      LOG("Depth %d, sees value: %d", d, current);

      if (d <= 0) {
        co_return current;
      }

      co_await inherit_coro_local();
      co_await depth_storage.set(current + 1);

      int result = co_await self(self, d - 1);
      co_return result;
    };
    co_return co_await nested_coro_impl(nested_coro_impl, depth);
  };

  int final_val = co_await nested_coro(5);
  LOG("Final value after 5 levels: %d", final_val);
  ASSERT(final_val == 5);
  ASSERT((co_await depth_storage.get()) == 0);

  LOG("Deep nesting test: OK");
  co_return;
}

// Concurrent sibling coroutines have isolated storage across suspension points
async<void> coro_local_isolation_test() {
  LOG("=== Isolation Local Storage Test ===");

  static coro_local<int> isolation_storage;

  event_st a_ready;
  event_st b_ready;
  int completed = 0;

  auto worker = [](int expected, event_st& my_ready, event_st& peer_ready, int& done) -> async<void> {
    co_await isolation_storage.set(expected);
    my_ready.set();
    co_await peer_ready;
    ASSERT((co_await isolation_storage.get()) == expected);
    ++done;
    co_return;
  };

  co_await when_all(worker(111, a_ready, b_ready, completed), worker(222, b_ready, a_ready, completed));
  ASSERT(completed == 2);

  LOG("Isolation test: OK");
  co_return;
}

// Complex type storage
async<void> coro_local_complex_type_test() {
  LOG("=== Complex Type Local Storage Test ===");

  struct ComplexData {
    int id;
    std::string name;
    std::vector<int> values;

    bool operator==(const ComplexData& other) const {
      return id == other.id && name == other.name && values == other.values;
    }
  };

  static coro_local<ComplexData> complex_storage;

  ComplexData data{42, "TestData", {1, 2, 3, 4, 5}};
  co_await complex_storage.set(data);
  ASSERT((co_await complex_storage.get()) == data);

  LOG("Complex type test: OK");
  co_return;
}

struct nonassignable_local_value {
  int value;

  explicit nonassignable_local_value(int v = 0) : value(v) {}
  nonassignable_local_value(const nonassignable_local_value&) = default;
  nonassignable_local_value(nonassignable_local_value&&) = default;
  nonassignable_local_value& operator=(const nonassignable_local_value&) = delete;
  nonassignable_local_value& operator=(nonassignable_local_value&&) = delete;
};

struct default_counting_local_value {
  inline static int defaults = 0;
  int value;

  default_counting_local_value() : value(0) {
    ++defaults;
  }

  explicit default_counting_local_value(int v) : value(v) {}
};

struct local_construction_counts {
  int copies_ = 0;
  int moves_ = 0;
  int live_ = 0;
};

struct counted_local_value {
  local_construction_counts* counts_;
  int value_ = 42;

  explicit counted_local_value(local_construction_counts& counts) : counts_(&counts) {
    ++counts_->live_;
  }
  counted_local_value(const counted_local_value& other) : counts_(other.counts_), value_(other.value_) {
    ++counts_->copies_;
    ++counts_->live_;
  }
  // A potentially throwing move prevents std::any's small-object storage from adding relocations.
  counted_local_value(counted_local_value&& other) : counts_(other.counts_), value_(other.value_) {
    ++counts_->moves_;
    ++counts_->live_;
  }
  ~counted_local_value() {
    --counts_->live_;
  }
};

async<void> coro_local_direct_construction_test() {
  local_construction_counts counts;
  {
    coro_local<counted_local_value> storage;
    co_await storage.set(counts);
    ASSERT(counts.copies_ == 0 && counts.moves_ == 0 && counts.live_ == 1);
    ASSERT((co_await storage.get_ptr())->value_ == 42);

    counted_local_value source{counts};
    source.value_ = 17;
    co_await storage.set(source);
    ASSERT(counts.copies_ == 1 && counts.moves_ == 0 && counts.live_ == 2);
    ASSERT((co_await storage.get_ptr())->value_ == 17);

    source.value_ = 23;
    co_await storage.set(std::move(source));
    // One move into the owning awaiter and one into storage.
    ASSERT(counts.copies_ == 1 && counts.moves_ == 2 && counts.live_ == 2);
    ASSERT((co_await storage.get_ptr())->value_ == 23);
    co_await storage.erase();
    ASSERT(counts.live_ == 1);
  }
  ASSERT(counts.live_ == 0);
}

async<void> read_inherited_without_default(coro_local<default_counting_local_value>& storage) {
  auto value = co_await storage.get();
  ASSERT(value.value == 42);
  ASSERT(default_counting_local_value::defaults == 0);
}

async<void> coro_local_lazy_default_test() {
  static coro_local<default_counting_local_value> storage;
  default_counting_local_value::defaults = 0;
  co_await storage.set(42);
  auto value = co_await storage.get();
  ASSERT(value.value == 42);
  ASSERT(default_counting_local_value::defaults == 0);
  co_await read_inherited_without_default(storage);
  co_await storage.erase();
  auto missing = co_await storage.get();
  ASSERT(missing.value == 0);
  ASSERT(default_counting_local_value::defaults == 1);
}

async<void> coro_local_nonassignable_test() {
  static coro_local<nonassignable_local_value> storage;
  auto missing = co_await storage.get();
  ASSERT(missing.value == 0);
  auto missing_optional = co_await storage.get_optional();
  ASSERT(!missing_optional);
  co_await storage.set(42);
  auto value = co_await storage.get();
  ASSERT(value.value == 42);
  auto optional = co_await storage.get_optional();
  ASSERT(optional && optional->value == 42);
  nonassignable_local_value replacement{53};
  co_await storage.set(replacement);
  auto updated = co_await storage.get();
  ASSERT(updated.value == 53);
  co_await storage.erase();
  ASSERT(!(co_await storage.has()));
}

#ifndef CORO_DISABLE_EXCEPTION
struct throwing_local_value {
  inline static int live = 0;
  inline static bool fail_copy = false;
  inline static bool fail_move = false;
  inline static bool fail_default = false;
  int value = 0;

  throwing_local_value() {
    if (fail_default) {
      throw std::runtime_error("local default failed");
    }
    ++live;
  }

  explicit throwing_local_value(int v) : value(v) {
    if (v < 0) {
      throw std::runtime_error("local conversion failed");
    }
    ++live;
  }

  throwing_local_value(const throwing_local_value& other) : value(other.value) {
    if (fail_copy) {
      throw std::runtime_error("local copy failed");
    }
    ++live;
  }

  throwing_local_value(throwing_local_value&& other) : value(other.value) {
    if (fail_move) {
      throw std::runtime_error("local move failed");
    }
    ++live;
  }

  throwing_local_value& operator=(const throwing_local_value& other) {
    if (fail_copy) {
      throw std::runtime_error("local copy failed");
    }
    value = other.value;
    return *this;
  }

  ~throwing_local_value() {
    --live;
  }
};

async<void> coro_local_failed_shadow(coro_local<throwing_local_value>& storage) {
  bool caught = false;
  try {
    co_await storage.set(-53);
  } catch (const std::runtime_error& error) {
    ASSERT(std::string_view(error.what()) == "local conversion failed");
    caught = true;
  }
  ASSERT(caught);
  auto* inherited = co_await storage.get_ptr();
  ASSERT(inherited && inherited->value == 42);
}

async<void> coro_local_failed_set_test() {
  static coro_local<throwing_local_value> storage;
  bool caught = false;
  try {
    co_await storage.set(-7);
  } catch (const std::runtime_error& error) {
    ASSERT(std::string_view(error.what()) == "local conversion failed");
    caught = true;
  }
  ASSERT(caught);
  ASSERT(!(co_await storage.has()));
  ASSERT((co_await storage.get_ptr()) == nullptr);
  ASSERT(throwing_local_value::live == 0);

  co_await storage.set(42);
  co_await coro_local_failed_shadow(storage);
  caught = false;
  try {
    co_await storage.set(-99);
  } catch (const std::runtime_error& error) {
    ASSERT(std::string_view(error.what()) == "local conversion failed");
    caught = true;
  }
  ASSERT(caught);
  auto* previous = co_await storage.get_ptr();
  ASSERT(previous && previous->value == 42);
  co_await storage.erase();
  ASSERT(throwing_local_value::live == 0);
}

async<void> coro_local_exception_test() {
  static coro_local<throwing_local_value> storage;
  ASSERT(throwing_local_value::live == 0);
  co_await storage.set(7);
  bool caught = false;
  try {
    co_await storage.set(-1);
  } catch (const std::runtime_error& error) {
    ASSERT(std::string_view(error.what()) == "local conversion failed");
    caught = true;
  }
  ASSERT(caught);

  throwing_local_value::fail_default = true;
  caught = false;
  try {
    auto stored = co_await storage.get();
    ASSERT(stored.value == 7);
  } catch (...) {
    caught = true;
  }
  ASSERT(!caught);
  throwing_local_value::fail_default = false;

  throwing_local_value::fail_copy = true;
  caught = false;
  try {
    [[maybe_unused]] auto value = co_await storage.get();
  } catch (const std::runtime_error& error) {
    ASSERT(std::string_view(error.what()) == "local copy failed");
    caught = true;
  }
  ASSERT(caught);
  caught = false;
  try {
    [[maybe_unused]] auto value = co_await storage.get_optional();
  } catch (const std::runtime_error& error) {
    ASSERT(std::string_view(error.what()) == "local copy failed");
    caught = true;
  }
  ASSERT(caught);
  throwing_local_value::fail_copy = false;

  // Direct return from await_resume avoids moving the copied value.
  {
    throwing_local_value::fail_move = true;
    auto copied = co_await storage.get();
    ASSERT(copied.value == 7);
    auto copied_opt = co_await storage.get_optional();
    ASSERT(copied_opt && copied_opt->value == 7);
    throwing_local_value::fail_move = false;
  }
  {
    throwing_local_value value{5};
    throwing_local_value::fail_move = true;
    caught = false;
    try {
      co_await storage.set(std::move(value));
    } catch (const std::runtime_error& error) {
      ASSERT(std::string_view(error.what()) == "local move failed");
      caught = true;
    }
    ASSERT(caught);
    throwing_local_value::fail_move = false;
  }
  auto* value = co_await storage.get_ptr();
  ASSERT(value && value->value == 7);
  co_await storage.erase();
  throwing_local_value::fail_default = true;
  caught = false;
  try {
    [[maybe_unused]] auto missing = co_await storage.get();
  } catch (const std::runtime_error& error) {
    ASSERT(std::string_view(error.what()) == "local default failed");
    caught = true;
  }
  throwing_local_value::fail_default = false;
  ASSERT(caught);
  ASSERT(throwing_local_value::live == 0);
}
#endif

struct lightweight_get_value {
  static inline int defaults = 0;
  static inline int copies = 0;
  static inline int moves = 0;

  int value = 0;
  char padding[64]{};

  lightweight_get_value() : value(11) {
    ++defaults;
  }
  explicit lightweight_get_value(int v) : value(v) {}
  lightweight_get_value(const lightweight_get_value& other) : value(other.value) {
    ++copies;
  }
  lightweight_get_value(lightweight_get_value&& other) noexcept : value(other.value) {
    ++moves;
  }
  lightweight_get_value& operator=(const lightweight_get_value&) = default;
  lightweight_get_value& operator=(lightweight_get_value&&) noexcept = default;
};

async<void> coro_local_lightweight_get_awaiter_test() {
  static coro_local<lightweight_get_value> storage;
  static_assert(sizeof(decltype(storage.get())) == 2 * sizeof(void*));
  static_assert(sizeof(decltype(storage.get_optional())) == 2 * sizeof(void*));

  lightweight_get_value::defaults = 0;
  lightweight_get_value::copies = 0;
  lightweight_get_value::moves = 0;

  auto missing = co_await storage.get();
  ASSERT(missing.value == 11);
  ASSERT(lightweight_get_value::defaults == 1);
  ASSERT(lightweight_get_value::copies == 0);
  ASSERT(lightweight_get_value::moves == 0);

  auto missing_opt = co_await storage.get_optional();
  ASSERT(!missing_opt.has_value());
  ASSERT(lightweight_get_value::defaults == 1);
  ASSERT(lightweight_get_value::copies == 0);
  ASSERT(lightweight_get_value::moves == 0);

  co_await storage.set(lightweight_get_value(77));
  lightweight_get_value::defaults = 0;
  lightweight_get_value::copies = 0;
  lightweight_get_value::moves = 0;

  auto stored = co_await storage.get();
  ASSERT(stored.value == 77);
  ASSERT(lightweight_get_value::defaults == 0);
  ASSERT(lightweight_get_value::copies == 1);
  ASSERT(lightweight_get_value::moves == 0);

  auto stored_opt = co_await storage.get_optional();
  ASSERT(stored_opt.has_value() && stored_opt->value == 77);
  ASSERT(lightweight_get_value::defaults == 0);
  ASSERT(lightweight_get_value::copies == 2);
  ASSERT(lightweight_get_value::moves == 0);

  auto get_aw = storage.get();
  auto via_var = co_await get_aw;
  ASSERT(via_var.value == 77);
  auto opt_aw = storage.get_optional();
  auto opt_via_var = co_await opt_aw;
  ASSERT(opt_via_var.has_value() && opt_via_var->value == 77);
}

async<void> run_all_tests() {
  co_await coro_local_lightweight_get_awaiter_test();
  co_await coro_local_direct_construction_test();
  co_await test_lazy_local_overrides();
  co_await coro_local_key_identity_test();
  co_await coro_local_erased_type_test();
  co_await coro_local_lazy_default_test();
  co_await coro_local_crud_test();
  co_await coro_local_nonassignable_test();
#ifndef CORO_DISABLE_EXCEPTION
  co_await coro_local_exception_test();
  co_await coro_local_failed_set_test();
#endif
  co_await coro_local_optional_test();
  co_await coro_local_string_test();
  co_await coro_local_deep_nesting_test();
  co_await coro_local_isolation_test();
  co_await coro_local_complex_type_test();

  LOG("\n=== All Local Storage Tests Passed ===");
  co_return;
}

int main() {
  test_read_only_local_inheritance();
  test_read_only_local_lifetime(false);
#ifndef CORO_SINGLE_THREAD
  test_read_only_local_lifetime(true);
#endif
  test_shared_inherited_local_cleanup();
  for (int depth : {1, 4}) {
    for (bool release_parents_first : {false, true}) {
      test_inherited_local_cleanup(depth, release_parents_first);
    }
  }
  test_inherited_local_cleanup(4, true, 2);
  test_deep_local_storage_lookup_and_cleanup();
  LOG("Local Storage test init");
  executor_loop executor;
  run_all_tests().detach(executor, [&] {
    executor.stop();
  });
  executor.run_loop();
  check_coro_leak();
  return 0;
}
