#define CORO_DEBUG_PROMISE_LEAK
#define CORO_DEBUG_LEAK_LOG test_leak_log
void test_leak_log(const char*, ...) noexcept;

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "assert_def.h"
#include "coro/channel.hpp"
#include "coro/condition_variable.hpp"
#include "coro/coro.hpp"
#include "coro/event.hpp"
#include "coro/executor_loop.hpp"
#include "coro/executor_poll.hpp"
#include "coro/mutex.hpp"
#include "coro/semaphore.hpp"
#include "coro/time.hpp"
#include "coro/wait_group.hpp"
#include "coro/when.hpp"
#include "log.h"
#include "retained_child.hpp"
#include "utils.hpp"

using namespace coro;

static_assert(noexcept(std::declval<awaitable_promise<int>&>().get_return_object()));
static_assert(noexcept(async<int>{std::declval<std::coroutine_handle<awaitable_promise<int>>>()}));
static_assert(noexcept(std::declval<async<int>&>().bind_executor(std::declval<executor&>())));
static_assert(noexcept(std::declval<const async<int>&>().get_executor()));
static_assert(noexcept(current_executor()));
static_assert(std::is_nothrow_move_constructible_v<async<int>>);
static_assert(std::is_nothrow_move_assignable_v<async<int>>);
static_assert(std::is_nothrow_destructible_v<async<int>>);
static_assert(std::is_nothrow_move_constructible_v<async<void>>);
static_assert(std::is_nothrow_move_assignable_v<async<void>>);
static_assert(std::is_nothrow_destructible_v<async<void>>);

async<int> lazy_value() {
  co_return 42;
}

void test_static_coroutine_lifetime() {
  {
    auto task = lazy_value();
    task.current_coro_handle_.resume();
    ASSERT(task.current_coro_handle_.done());
    ASSERT(task.await_resume() == 42);
  }
  // Static init/teardown runs before/after inline static reference aliases; dump() uses get_leak_state().
  debug_coro_promise::dump();
}

thread_local bool reenter_leak_log = false;
thread_local int reentered_leak_logs = 0;

void test_leak_log(const char* format, ...) noexcept {
  (void)format;
  if (std::exchange(reenter_leak_log, false)) {
    auto nested = lazy_value();
    ++reentered_leak_logs;
  }
}

void test_reentrant_leak_log() {
  for (int phase = 0; phase < 3; ++phase) {
    auto completed = std::async(std::launch::async, [phase] {
      reentered_leak_logs = 0;
      reenter_leak_log = phase == 0;
      {
        auto task = lazy_value();
        if (phase == 1) {
          reenter_leak_log = true;
          debug_coro_promise::dump();
        }
        if (phase == 2) {
          reenter_leak_log = true;
        }
      }
      ASSERT(reentered_leak_logs == 1);
    });
    ASSERT(completed.wait_for(5s) == std::future_status::ready);
    completed.get();
    check_coro_leak();
  }
}

async<void> child_without_executor(int& value) {
  value = 42;
  co_return;
}

async<void> spawn_local_without_executor(int& value) {
  co_await spawn_local(child_without_executor(value));
}

async<void> alignment_argument([[maybe_unused]] std::align_val_t alignment) {
  co_return;
}

using frame_parameter = retained_child_test::frame_owner;

struct retaining_start_executor : executor_poll {
  std::function<void()> pending_;

  // A same-named method on a custom executor must never bypass its dispatch policy.
  bool can_inline_detach() const noexcept {
    return true;
  }

  void dispatch(std::function<void()> callback) override {
    pending_ = callback;
  }
};

async<void> detached_start([[maybe_unused]] frame_parameter parameter, executor& expected, bool& completed) {
  ASSERT(co_await current_executor() == &expected);
  completed = true;
}

void test_detach_queued_start_ownership() {
  for (bool discard : {false, true}) {
    retaining_start_executor selected;
    retaining_start_executor fallback;
    ASSERT(selected.poll_one() == 0);  // Even on the driver thread, honor the dispatch override.
    int live = 0;
    bool completed = false;
    auto task = detached_start(frame_parameter{live}, selected, completed).bind_executor(selected);
    task.detach(fallback);
    ASSERT(!task.current_coro_handle_);
    ASSERT(selected.pending_ && !fallback.pending_);
    ASSERT(live == 1);
    ASSERT(!completed);
    auto duplicate = selected.pending_;
    if (!discard) {
      selected.pending_();
      // The completed frame is destroyed immediately even while a callback copy still exists.
      ASSERT(live == 0);
      duplicate();
    }
    selected.pending_ = nullptr;
    duplicate = nullptr;
    ASSERT(completed == !discard);
    ASSERT(live == 0);
    check_coro_leak();
  }
}

async<void> gated_child_without_executor(event_st& gate) {
  co_await gate;
}

template <typename T>
async<T> manually_started_pending_task([[maybe_unused]] frame_parameter parameter, event_st& gate, bool& completed, bool use_spawn_local,
                                       [[maybe_unused]] bool fail) {
  if (use_spawn_local) {
    co_await spawn_local(gated_child_without_executor(gate));
  } else {
    co_await gate;
  }
  completed = true;
#ifndef CORO_DISABLE_EXCEPTION
  if (fail) {
    throw std::runtime_error("manually started task failed");
  }
#endif
  if constexpr (std::is_void_v<T>) {
    co_return;
  } else {
    co_return 42;
  }
}

template <typename T>
void test_manually_started_pending_task(bool use_spawn_local, bool replace, bool fail) {
  event_st gate;
  int live = 0;
  bool completed = false;
  bool replacement_completed = false;
  {
    auto task = manually_started_pending_task<T>(frame_parameter{live}, gate, completed, use_spawn_local, fail);
    task.current_coro_handle_.resume();
    ASSERT(!task.current_coro_handle_.done());
    ASSERT(!completed);
    ASSERT(live == 1);
    if (replace) {
      task = manually_started_pending_task<T>(frame_parameter{live}, gate, replacement_completed, false, false);
      ASSERT(live == 2);
    }
  }
  // Dropping the started owner detaches it; the suspended frame remains alive until the gate opens.
  ASSERT(live == 1);
  ASSERT(!completed);
  gate.set();
  ASSERT(completed);
  ASSERT(!replacement_completed);
  ASSERT(live == 0);
  check_coro_leak();
}

template <typename T>
async<T> child_with_frame_parameter([[maybe_unused]] frame_parameter parameter, bool delayed, [[maybe_unused]] bool fail, bool* started = nullptr) {
  if (started) {
    *started = true;
  }
  if (delayed) {
    co_await sleep(0ns);
  }
#ifndef CORO_DISABLE_EXCEPTION
  if (fail) {
    throw std::runtime_error("child frame failure");
  }
#endif
  if constexpr (!std::is_void_v<T>) {
    co_return 42;
  }
}

template <bool ANY, typename T>
auto combine_vector(async<T> task) {
  std::vector<async<T>> tasks;
  tasks.push_back(std::move(task));
  if constexpr (ANY) {
    return when_any(std::move(tasks));
  } else {
    return when_all(std::move(tasks));
  }
}

template <bool ANY, typename T>
async<void> await_child_frame_cleanup(bool delayed, bool fail, bool& completed) {
  int live = 0;
  for (bool vector_input : {false, true}) {
    bool caught = false;
#ifndef CORO_DISABLE_EXCEPTION
    try {
#endif
      if (vector_input) {
        co_await combine_vector<ANY>(child_with_frame_parameter<T>(frame_parameter{live}, delayed, fail));
      } else if constexpr (ANY) {
        co_await when_any(child_with_frame_parameter<T>(frame_parameter{live}, delayed, fail));
      } else {
        co_await when_all(child_with_frame_parameter<T>(frame_parameter{live}, delayed, fail));
      }
#ifndef CORO_DISABLE_EXCEPTION
    } catch (const std::runtime_error& error) {
      ASSERT(std::string_view(error.what()) == "child frame failure");
      caught = true;
    }
#endif
    ASSERT(caught == fail);
    ASSERT(live == 0);
  }
  completed = true;
}

template <bool ANY, typename T>
void test_child_frame_cleanup() {
  for (bool delayed : {false, true}) {
    for (bool fail : {false, true}) {
#ifdef CORO_DISABLE_EXCEPTION
      if (fail) {
        continue;
      }
#endif
      executor_poll executor;
      bool completed = false;
      spawn(executor, await_child_frame_cleanup<ANY, T>(delayed, fail, completed));
      while (!completed) {
        executor.poll_one();
      }
      check_coro_leak();
    }
  }
}

template <typename T>
void test_callback_child_frame_cleanup() {
  for (bool delayed : {false, true}) {
    for (bool fail : {false, true}) {
#ifdef CORO_DISABLE_EXCEPTION
      if (fail) {
        continue;
      }
#endif
      executor_poll executor;
      int live = 0;
      bool completed = false;
      auto completion = [&](auto... values) {
        ASSERT(!fail);
        ASSERT(live == 0);
        ((ASSERT(values == 42)), ...);
        completed = true;
      };
      auto task = child_with_frame_parameter<T>(frame_parameter{live}, delayed, fail);
#ifndef CORO_DISABLE_EXCEPTION
      task.detach(executor, completion, [&](std::exception_ptr error) {
        ASSERT(fail);
        ASSERT(live == 0);
        bool caught = false;
        try {
          std::rethrow_exception(error);
        } catch (const std::runtime_error& failure) {
          ASSERT(std::string_view(failure.what()) == "child frame failure");
          caught = true;
        }
        ASSERT(caught);
        completed = true;
      });
#else
      task.detach(executor, completion);
#endif
      while (!completed) {
        executor.poll_one();
      }
      check_coro_leak();
    }
  }
}

struct tracked_result {
  int* live;

  explicit tracked_result(int& count) : live(&count) {
    ++*live;
  }
  tracked_result(tracked_result&& other) noexcept : live(other.live) {
    ++*live;
  }
  tracked_result(const tracked_result&) = delete;
  ~tracked_result() {
    --*live;
  }
};

async<tracked_result> child_with_tracked_result(int& live, bool delayed) {
  if (delayed) {
    co_await sleep(0ns);
  }
  co_return tracked_result{live};
}

async<void> gated_loser(std::function<void()>& release, bool& completed) {
  co_await callback_awaiter<void>([&release](std::function<void()> callback) {
    release = std::move(callback);
  });
  completed = true;
}

template <bool ANY>
async<void> await_result_cleanup(bool delayed, bool& completed) {
  int live = 0;
  {
    if constexpr (ANY) {
      auto result = co_await when_any(child_with_tracked_result(live, delayed));
      ASSERT(result.index == 0);
    } else {
      auto result = co_await when_all(child_with_tracked_result(live, delayed));
      ASSERT(result.live == &live);
    }
  }
  ASSERT(live == 0);
  {
    auto result = co_await combine_vector<ANY>(child_with_tracked_result(live, delayed));
    if constexpr (ANY) {
      ASSERT(result.second.live == &live);
    } else {
      ASSERT(result.front().live == &live);
    }
  }
  ASSERT(live == 0);
  if constexpr (ANY) {
    std::function<void()> release;
    bool loser_completed = false;
    {
      auto result = co_await when_any(child_with_tracked_result(live, delayed), gated_loser(release, loser_completed));
      ASSERT(result.index == 0);
      ASSERT(!loser_completed);
    }
    ASSERT(live == 0);
    ASSERT(release);
    release();
    ASSERT(loser_completed);
  } else {
    {
      auto results = co_await when_all(child_with_tracked_result(live, delayed), child_with_tracked_result(live, delayed));
      ASSERT(std::get<0>(results).live == &live);
      ASSERT(std::get<1>(results).live == &live);
    }
    ASSERT(live == 0);
#ifndef CORO_DISABLE_EXCEPTION
    bool caught = false;
    try {
      co_await when_all(child_with_tracked_result(live, false), child_with_frame_parameter<void>(frame_parameter{live}, delayed, true));
    } catch (const std::runtime_error&) {
      caught = true;
    }
    ASSERT(caught);
    ASSERT(live == 0);
#endif
  }
  completed = true;
}

template <bool ANY>
void test_combined_result_cleanup() {
  for (bool delayed : {false, true}) {
    executor_poll executor;
    bool completed = false;
    spawn(executor, await_result_cleanup<ANY>(delayed, completed));
    while (!completed) {
      executor.poll_one();
    }
    check_coro_leak();
  }
}

#ifndef CORO_DISABLE_EXCEPTION
struct rejecting_executor : executor_poll {
  void dispatch(std::function<void()>) override {
    throw std::bad_alloc();
  }
  void post(std::function<void()>) override {
    throw std::bad_alloc();
  }
};

template <typename T>
async<void> await_rejected_child(executor& child_executor, bool& completed) {
  int live = 0;
  bool caught = false;
  try {
    co_await child_with_frame_parameter<T>(frame_parameter{live}, true, false).bind_executor(child_executor);
  } catch (const std::bad_alloc&) {
    caught = true;
  }
  ASSERT(caught);
  ASSERT(live == 0);
  completed = true;
}

template <typename T>
void test_rejected_child_cleanup() {
  executor_poll parent_executor;
  rejecting_executor child_executor;
  bool completed = false;
  spawn(parent_executor, await_rejected_child<T>(child_executor, completed));
  while (!completed) {
    parent_executor.poll_one();
  }
  check_coro_leak();
}

template <typename T>
async<void> await_partial_launch_cleanup(executor& parent_executor, executor& child_executor, int rejected_index, bool delayed, bool& completed) {
  int live = 0;
  bool started[3]{};
  auto first = child_with_frame_parameter<T>(frame_parameter{live}, delayed, false, &started[0])
                   .bind_executor(rejected_index == 0 ? child_executor : parent_executor);
  auto second = child_with_frame_parameter<T>(frame_parameter{live}, delayed, false, &started[1])
                    .bind_executor(rejected_index == 1 ? child_executor : parent_executor);
  auto third = child_with_frame_parameter<T>(frame_parameter{live}, delayed, false, &started[2])
                   .bind_executor(rejected_index == 2 ? child_executor : parent_executor);
  bool caught = false;
  try {
    co_await when_all(std::move(first), std::move(second), std::move(third));
  } catch (const std::bad_alloc&) {
    caught = true;
  }
  ASSERT(caught);
  ASSERT(live == 0);
  for (int index = 0; index < 3; ++index) {
    ASSERT(started[index] == (index < rejected_index));
  }
  completed = true;
}

template <typename T>
void test_partial_launch_cleanup() {
  for (bool delayed : {false, true}) {
    for (int rejected_index = 0; rejected_index < 3; ++rejected_index) {
      executor_poll parent_executor;
      rejecting_executor child_executor;
      bool completed = false;
      spawn(parent_executor, await_partial_launch_cleanup<T>(parent_executor, child_executor, rejected_index, delayed, completed));
      while (!completed) {
        parent_executor.poll_one();
      }
      check_coro_leak();
    }
  }
}

struct releasing_rejecting_executor : rejecting_executor {
  event& gate_;

  explicit releasing_rejecting_executor(event& gate) : gate_(gate) {}

  void dispatch(std::function<void()> task) override {
    gate_.set();
    rejecting_executor::dispatch(std::move(task));
  }
};

async<void> gated_launch_child(event& gate, std::atomic<bool>& child_completed) {
  co_await gate;
  child_completed.store(true, std::memory_order_release);
}

async<void> await_partial_launch_across_threads(executor& child_executor, executor& rejecting, event& gate, std::atomic<bool>& child_completed,
                                                bool& completed) {
  bool caught = false;
  try {
    co_await when_all(gated_launch_child(gate, child_completed).bind_executor(child_executor), lazy_value().bind_executor(rejecting), lazy_value());
  } catch (const std::bad_alloc&) {
    caught = true;
  }
  ASSERT(caught);
  ASSERT(child_completed.load(std::memory_order_acquire));
  completed = true;
}

void test_partial_launch_across_threads() {
  for (int iteration = 0; iteration < 128; ++iteration) {
    event gate;
    executor_poll parent_executor;
    executor_loop child_executor;
    releasing_rejecting_executor rejecting(gate);
    std::atomic<bool> child_completed{false};
    bool completed = false;
    std::thread worker([&child_executor] {
      child_executor.run_loop();
    });
    spawn(parent_executor, await_partial_launch_across_threads(child_executor, rejecting, gate, child_completed, completed));
    while (!completed) {
      parent_executor.poll_one();
    }
    child_executor.stop();
    worker.join();
    check_coro_leak();
  }
}

struct tracked_failure : std::exception {
  int* live;

  explicit tracked_failure(int& count) : live(&count) {
    ++*live;
  }
  tracked_failure(const tracked_failure& other) : live(other.live) {
    ++*live;
  }
  ~tracked_failure() override {
    --*live;
  }
};

template <typename T>
async<T> child_with_tracked_failure(int& live, bool delayed) {
  if (delayed) {
    co_await sleep(0ns);
  }
  throw tracked_failure{live};
  if constexpr (!std::is_void_v<T>) {
    co_return 42;
  }
}

async<void> await_partial_launch_error_cleanup(executor& rejecting, bool delayed, bool& completed) {
  int live = 0;
  bool caught = false;
  try {
    // Exercise the single non-void result path with a move-only, non-default-constructible value.
    co_await when_all(child_with_tracked_result(live, delayed), lazy_value().bind_executor(rejecting));
  } catch (const std::bad_alloc&) {
    caught = true;
  }
  ASSERT(caught);
  ASSERT(live == 0);

  caught = false;
  try {
    co_await when_all(child_with_tracked_failure<void>(live, delayed), lazy_value().bind_executor(rejecting));
  } catch (const std::bad_alloc&) {
    // The launch error is recorded before a suspended child can fail.
    ASSERT(delayed);
    caught = true;
  } catch (const tracked_failure& error) {
    // An immediate child error must not be replaced by the later launch failure.
    ASSERT(!delayed);
    ASSERT(error.live == &live);
    caught = true;
  }
  ASSERT(caught);
  ASSERT(live == 0);
  completed = true;
}

void test_partial_launch_error_cleanup() {
  for (bool delayed : {false, true}) {
    executor_poll parent_executor;
    rejecting_executor rejecting;
    bool completed = false;
    spawn(parent_executor, await_partial_launch_error_cleanup(rejecting, delayed, completed));
    while (!completed) {
      parent_executor.poll_one();
    }
    check_coro_leak();
  }
}

template <bool ANY, typename T>
async<void> await_exception_cleanup(bool delayed, bool& completed) {
  int live = 0;
  bool caught = false;
  try {
    if constexpr (ANY) {
      co_await when_any(child_with_tracked_failure<T>(live, delayed));
    } else {
      co_await when_all(child_with_tracked_failure<T>(live, delayed));
    }
  } catch (const tracked_failure& error) {
    ASSERT(error.live == &live);
    caught = true;
  }
  ASSERT(caught);
  ASSERT(live == 0);
  caught = false;
  try {
    co_await combine_vector<ANY>(child_with_tracked_failure<T>(live, delayed));
  } catch (const tracked_failure&) {
    caught = true;
  }
  ASSERT(caught);
  ASSERT(live == 0);
  caught = false;
  if constexpr (ANY) {
    std::function<void()> release;
    bool loser_completed = false;
    try {
      co_await when_any(child_with_tracked_failure<T>(live, delayed), gated_loser(release, loser_completed));
    } catch (const tracked_failure&) {
      caught = true;
    }
    ASSERT(caught);
    ASSERT(live == 0);
    ASSERT(release);
    ASSERT(!loser_completed);
    release();
    ASSERT(loser_completed);
  } else {
    try {
      co_await when_all(child_with_tracked_failure<T>(live, false), child_with_tracked_failure<T>(live, delayed));
    } catch (const tracked_failure&) {
      caught = true;
    }
    ASSERT(caught);
    ASSERT(live == 0);
  }
  completed = true;
}

template <bool ANY, typename T>
void test_combined_exception_cleanup() {
  for (bool delayed : {false, true}) {
    executor_poll executor;
    bool completed = false;
    spawn(executor, await_exception_cleanup<ANY, T>(delayed, completed));
    while (!completed) {
      executor.poll_one();
    }
    check_coro_leak();
  }
}
#endif

void test_frame_thread_transfer_and_teardown() {
  std::vector<async<int>> tasks;
  std::thread producer([&] {
    for (int i = 0; i < 16; ++i) {
      tasks.push_back(lazy_value());
    }
  });
  producer.join();
  std::thread consumer([&] {
    auto local = lazy_value();  // Initialize this thread's cache while keeping its frame in use.
    for (auto& task : tasks) {
      task.current_coro_handle_.resume();
      ASSERT(task.await_resume() == 42);
    }
    tasks.clear();
    auto reused = lazy_value();  // May reuse a frame allocated by the exited producer thread.
    reused.current_coro_handle_.resume();
    ASSERT(reused.await_resume() == 42);
  });
  consumer.join();

  // MinGW emutls can free TLS storage before calling its destructor. Keep this guard stateless:
  // allocations during teardown must not invalidate the completion state used by the test.
  static int completed = 0;
  completed = 0;
  std::thread teardown([] {
    struct late_task {
      ~late_task() {
        ASSERT(!detail::cached_callbacks.available_);
        executor_poll exec;
        bool called = false;
        exec.post([&called] {
          called = true;
        });
        exec.poll_one();
        ASSERT(called);
#ifdef CORO_ENABLE_FRAME_CACHE
        ASSERT(!detail::cached_frames.available_);
#endif
        auto task = child_without_executor(completed);
        task.current_coro_handle_.resume();
      }
    };
    // Initialized before the frame cache, so its destructor runs after the cache's destructor.
    thread_local late_task late;
    (void)late;
    executor_poll exec;
    exec.post([] {});
    exec.poll_one();
#ifdef CORO_ENABLE_FRAME_CACHE
    // Initialize cleanup even when the configured limit excludes all coroutine frames.
    auto* frame = awaitable_promise<void>::operator new(1);
    awaitable_promise<void>::operator delete(frame, 1);
#endif
    auto task = lazy_value();
    task.current_coro_handle_.resume();
    ASSERT(task.await_resume() == 42);
    ASSERT(completed == 0);
  });
  teardown.join();
  ASSERT(completed == 42);
  check_coro_leak();
}

void test_poll_dispatch_threads() {
  executor_poll exec;
  const auto owner = std::this_thread::get_id();
  int calls = 0;
  exec.dispatch([&] {
    ASSERT(std::this_thread::get_id() == owner);
    ++calls;
  });
  ASSERT(calls == 0);  // The executor has not selected its polling thread yet.
  exec.poll_one();
  ASSERT(calls == 1);

  for (int iteration = 0; iteration < 4; ++iteration) {
    const int before = calls;
    exec.dispatch([&] {
      exec.dispatch([&] {
        ++calls;
      });
    });
    ASSERT(calls == before + 1);

    std::thread producer([&] {
      executor_poll local;
      local.poll_one();
      bool inline_call = false;
      local.dispatch([&] {
        inline_call = true;
      });
      ASSERT(inline_call);
      exec.dispatch([&] {
        ASSERT(std::this_thread::get_id() == owner);
        ++calls;
      });
      ASSERT(calls == before + 1);  // This thread owns local, but not exec.
    });
    producer.join();
    exec.poll_one();
    ASSERT(calls == before + 2);
  }
}

void test_alignment_argument() {
  for (auto alignment : {std::size_t{0}, std::size_t{64}, std::size_t{4096}, std::numeric_limits<std::size_t>::max()}) {
    auto task = alignment_argument(std::align_val_t{static_cast<std::size_t>(alignment)});
    task.current_coro_handle_.resume();
    ASSERT(task.current_coro_handle_.done());
  }
}

#ifdef CORO_TEST_ALIGNED_COROUTINE_ALLOCATION
struct alignas(256) aligned_result {
  int value;
};

async<aligned_result> aligned_value() {
  co_return aligned_result{42};
}

async<void> aligned_local(std::uintptr_t& address) {
  alignas(256) char storage[256]{};
  storage[0] = 42;
  address = reinterpret_cast<std::uintptr_t>(storage);
  co_await std::suspend_always{};
  ASSERT(reinterpret_cast<std::uintptr_t>(storage) == address);
  ASSERT(storage[0] == 42);
}

void test_aligned_promise() {
  std::uintptr_t address = 0;
  auto local = aligned_local(address);
  local.current_coro_handle_.resume();
  ASSERT(address % 256 == 0);
  local.current_coro_handle_.resume();
  ASSERT(local.current_coro_handle_.done());
  std::vector<async<aligned_result>> tasks;
  for (int index = 0; index < 128; ++index) {
    tasks.push_back(aligned_value());
  }
  for (auto& task : tasks) {
    ASSERT(reinterpret_cast<std::uintptr_t>(&task.current_coro_handle_.promise()) % alignof(awaitable_promise<aligned_result>) == 0);
    task.current_coro_handle_.resume();
    ASSERT(task.current_coro_handle_.done());
    ASSERT(task.await_resume().value == 42);
  }
}
#endif

// The throwing cases run in separate processes. Only termination on the first
// rejected submission is a pass. Propagation, retry and inline fallback all fail.
struct handoff_executor : executor_poll {
  bool reject = false;
  int posts = 0;

  void check_submission() const {
#ifndef CORO_DISABLE_EXCEPTION
    if (!reject) {
      return;
    }
    static bool attempted = false;
    if (std::exchange(attempted, true)) {
      std::_Exit(2);
    }
    std::set_terminate([] {
      std::_Exit(std::current_exception() ? 0 : 1);
    });
    throw std::bad_alloc{};
#endif
  }

  void post(std::function<void()> fn) override {
    ++posts;
    check_submission();
    executor_poll::post(std::move(fn));
  }

  void dispatch(std::function<void()> fn) override {
    check_submission();
    executor_poll::dispatch(std::move(fn));
  }

  void post_delayed_ns(std::function<void()>, std::uint64_t) override {
    ASSERT(false && "handoffs must not depend on timer support");
  }
};

template <typename AWAITER>
async<void> check_waiter_result(AWAITER op) {
  co_await op;
}

template <typename AWAITER, typename EXPECTED>
async<void> check_waiter_result(AWAITER op, EXPECTED expected) {
  ASSERT((co_await op) == expected);
}

void check_immediate(async<void> task) {
  task.current_coro_handle_.resume();
  ASSERT(task.await_ready());
  task.await_resume();
}

template <typename MUTEX>
void test_waiter_posts(std::string_view reject = {}) {
  auto check = [&](std::string_view name, async<void> first, async<void> second, auto notify) {
    handoff_executor exec;
    executor_poll other;
    auto a = first.bind_executor(exec);
    auto b = second.bind_executor(other);
    a.current_coro_handle_.resume();
    b.current_coro_handle_.resume();
    ASSERT(!a.await_ready() && !b.await_ready());
    exec.reject = reject == name;
    notify();
    ASSERT(exec.posts == 1);
    ASSERT(!a.await_ready() && !b.await_ready());
    ASSERT(other.poll_one() == 1 && b.await_ready() && !a.await_ready());
    ASSERT(exec.poll_one() == 1 && a.await_ready());
    ASSERT(other.poll_one() == 0 && exec.poll_one() == 0);
    a.await_resume();
    b.await_resume();
  };

  event_t<MUTEX> evt;
  check("event", check_waiter_result(evt.wait()), check_waiter_result(evt.wait()), [&] {
    evt.set();
    evt.set();
  });

  wait_group_t<MUTEX> group;
  group.add(1);
  check("group", check_waiter_result(group.wait()), check_waiter_result(group.wait()), [&] {
    group.done();
  });
  ASSERT(group.get_count() == 0);

  counting_semaphore_t<MUTEX> sem(0);
  check("semaphore", check_waiter_result(sem.acquire(2)), check_waiter_result(sem.acquire()), [&] {
    sem.release(3);
  });
  ASSERT(sem.available() == 0);

  condition_variable_t<MUTEX> cv;
  dummy_mutex lock;
  check("notify_all", check_waiter_result(cv.wait(lock)), check_waiter_result(cv.wait(lock)), [&] {
    cv.notify_all();
  });

  check("notify_one", check_waiter_result(cv.wait(lock)), check_waiter_result(cv.wait(lock)), [&] {
    cv.notify_one();
    cv.notify_one();
  });

  channel<int, MUTEX> senders;
  check("close_send", check_waiter_result(senders.send(1), false), check_waiter_result(senders.send(2), false), [&] {
    senders.close();
  });
  channel<int, MUTEX> receivers;
  check("close_recv", check_waiter_result(receivers.recv(), std::nullopt), check_waiter_result(receivers.recv(), std::nullopt), [&] {
    receivers.close();
  });
  channel<int, MUTEX> direct;
  check("send", check_waiter_result(direct.recv(), 42), check_waiter_result(direct.recv(), 43), [&] {
    check_immediate(check_waiter_result(direct.send(42), true));
    check_immediate(check_waiter_result(direct.send(43), true));
  });
  for (int capacity : {0, 1}) {
    channel<int, MUTEX> queue(capacity);
    if (capacity) {
      check_immediate(check_waiter_result(queue.send(0), true));
    }
    check(capacity ? "buffered_recv" : "recv", check_waiter_result(queue.send(1), true), check_waiter_result(queue.send(2), true), [&] {
      for (int i = 1 - capacity; i <= 2; ++i) {
        check_immediate(check_waiter_result(queue.recv(), i));
      }
    });
  }
  channel<int, MUTEX> broadcast;
  check("broadcast", check_waiter_result(broadcast.recv(), 42), check_waiter_result(broadcast.recv(), 42), [&] {
    check_immediate(check_waiter_result(broadcast.broadcast(42), std::size_t{2}));
  });
}

void test_mutex_handoff(bool reject) {
  handoff_executor exec;
  coro::mutex mtx;
  ASSERT(mtx.try_lock());
  auto task = check_waiter_result(mtx.scoped_lock()).bind_executor(exec);
  task.current_coro_handle_.resume();
  ASSERT(!task.await_ready());
  exec.reject = reject;
  mtx.unlock();
  ASSERT(exec.posts == 1 && !task.await_ready() && mtx.is_locked());
  ASSERT(exec.poll_one() == 1 && task.await_ready() && !mtx.is_locked());
  task.await_resume();
}

#ifndef CORO_DISABLE_EXCEPTION
void test_rejected_resume(std::string_view op) {
  handoff_executor parent;
  if (op == "callback") {
    std::function<void()> release;
    bool done = false;
    auto task = gated_loser(release, done).bind_executor(parent);
    task.current_coro_handle_.resume();
    ASSERT(release && !done);
    parent.reject = true;
    release();
    return;
  }

  // Finish on a separate executor after the parent has suspended.
  executor_poll child;
  int value = 0;
  auto complete = [&](auto group) {
    auto task = group.bind_executor(parent);
    task.current_coro_handle_.resume();
    ASSERT(parent.poll_one() == 1 && !task.await_ready());
    parent.reject = true;
    ASSERT(child.poll_one() == 1);
  };
  auto task = child_without_executor(value).bind_executor(child);
  if (op == "all") {
    complete(when_all(std::move(task)));
  } else if (op == "any") {
    complete(when_any(std::move(task)));
  } else {
    std::vector<async<void>> tasks;
    tasks.push_back(std::move(task));
    if (op == "all_vector") {
      complete(when_all(std::move(tasks)));
    } else if (op == "any_vector") {
      complete(when_any(std::move(tasks)));
    }
  }
}
#endif

int main([[maybe_unused]] int argc, [[maybe_unused]] char** argv) {
#ifndef CORO_DISABLE_EXCEPTION
  if (argc == 3) {
    std::string_view kind = argv[1], op = argv[2];
    try {
      if (kind == "mt") {
        test_waiter_posts<std::mutex>(op);
      } else if (kind == "st") {
        test_waiter_posts<dummy_mutex>(op);
      } else if (op == "mutex") {
        test_mutex_handoff(true);
      } else {
        test_rejected_resume(op);
      }
    } catch (...) {
      return 1;
    }
    return 1;
  }
#endif
  test_waiter_posts<std::mutex>();
  test_waiter_posts<dummy_mutex>();
  test_mutex_handoff(false);
  check_coro_leak();
  test_detach_queued_start_ownership();
  for (bool worker : {false, true}) {
    retained_child_test::run<int>(false, worker);
    retained_child_test::run<void>(false, worker);
#ifndef CORO_DISABLE_EXCEPTION
    retained_child_test::run<int>(true, worker);
    retained_child_test::run<void>(true, worker);
#endif
    check_coro_leak();
  }
  for (bool use_spawn_local : {false, true}) {
    for (bool replace : {false, true}) {
      test_manually_started_pending_task<void>(use_spawn_local, replace, false);
      test_manually_started_pending_task<int>(use_spawn_local, replace, false);
#ifndef CORO_DISABLE_EXCEPTION
      test_manually_started_pending_task<void>(use_spawn_local, replace, true);
      test_manually_started_pending_task<int>(use_spawn_local, replace, true);
#endif
    }
  }
  test_reentrant_leak_log();
#ifndef CORO_DISABLE_EXCEPTION
  test_rejected_child_cleanup<int>();
  test_rejected_child_cleanup<void>();
  test_partial_launch_cleanup<int>();
  test_partial_launch_cleanup<void>();
  test_partial_launch_across_threads();
  test_partial_launch_error_cleanup();
#endif
  test_callback_child_frame_cleanup<int>();
  test_callback_child_frame_cleanup<void>();
  test_child_frame_cleanup<false, int>();
  test_child_frame_cleanup<false, void>();
  test_child_frame_cleanup<true, int>();
  test_child_frame_cleanup<true, void>();
  test_combined_result_cleanup<false>();
  test_combined_result_cleanup<true>();
#ifndef CORO_DISABLE_EXCEPTION
  test_combined_exception_cleanup<false, int>();
  test_combined_exception_cleanup<false, void>();
  test_combined_exception_cleanup<true, int>();
  test_combined_exception_cleanup<true, void>();
#endif
  test_alignment_argument();
  test_frame_thread_transfer_and_teardown();
  test_poll_dispatch_threads();
#ifdef CORO_TEST_ALIGNED_COROUTINE_ALLOCATION
  test_aligned_promise();
#endif
  ASSERT(reinterpret_cast<std::uintptr_t>(&L_O_G_NS_MUTEX::mutex()) % alignof(std::mutex) == 0);
  check_coro_leak();

  {
    auto task = lazy_value();
    (void)task;
  }

  check_coro_leak();

  int value = 0;
  {
    executor_poll executor;
    spawn(executor, child_without_executor(value));
    ASSERT(debug_coro_promise::debug_coro_leak.size() == 1);
  }
  ASSERT(value == 0);
  check_coro_leak();

  {
    auto task = spawn_local_without_executor(value);
    task.current_coro_handle_.resume();
    ASSERT(task.current_coro_handle_.done());
  }

  ASSERT(value == 42);
  check_coro_leak();

  value = 0;
  {
    // Retain the lazy spawn across the full-expression that creates its child.
    auto task = spawn_local(child_without_executor(value));
    ASSERT(debug_coro_promise::debug_coro_leak.size() == 2);
    task.current_coro_handle_.resume();
    ASSERT(task.current_coro_handle_.done());
  }
  ASSERT(value == 42);
  check_coro_leak();

  value = 0;
  {
    auto task = spawn_local(child_without_executor(value));
    (void)task;
  }
  ASSERT(value == 0);
  check_coro_leak();

  {
    auto child = child_without_executor(value);
    auto task = spawn_local(child);
    ASSERT(!child.current_coro_handle_);
    task.current_coro_handle_.resume();
    ASSERT(task.current_coro_handle_.done());
  }
  ASSERT(value == 42);
  check_coro_leak();

  value = 0;
  {
    executor_poll executor;
    auto task = spawn_local(child_without_executor(value)).bind_executor(executor);
    task.current_coro_handle_.resume();
    ASSERT(task.current_coro_handle_.done());
    ASSERT(value == 0);
    executor.poll_one();
    ASSERT(value == 42);
  }
  check_coro_leak();
  return 0;
}
