/// config debug
#define CORO_DEBUG_PROMISE_LEAK
// #define CORO_DISABLE_EXCEPTION

#include <atomic>
#include <functional>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <vector>

#include "assert_def.h"
#include "atomic_state.hpp"
#include "coro.hpp"
#include "log.h"
#include "test_helpers.hpp"
#include "utils.hpp"

using namespace coro;

struct initializer_list_when_result {
  int value_;

  explicit initializer_list_when_result(int value) : value_(value) {}
  initializer_list_when_result(std::initializer_list<int>) : value_(-1) {}
  initializer_list_when_result(const initializer_list_when_result&) = delete;
  initializer_list_when_result(initializer_list_when_result&&) = default;

  operator int() const noexcept {
    return value_;
  }
};

async<void> test_when_all_single_result_construction() {
  auto result = co_await when_all(
      []() -> async<void> {
        co_return;
      }(),
      []() -> async<initializer_list_when_result> {
        co_return initializer_list_when_result(42);
      }());
  // Brace initialization would select the initializer_list overload instead of moving.
  ASSERT(result.value_ == 42);

  auto tuple = co_await when_all([]() -> async<std::tuple<std::unique_ptr<int>, int>> {
    co_return std::make_tuple(std::make_unique<int>(17), 23);
  }());
  ASSERT(*std::get<0>(tuple) == 17 && std::get<1>(tuple) == 23);
}

struct counted_when_result {
  int* moves_;
  int value_;

  counted_when_result(int& moves, int value) : moves_(&moves), value_(value) {}
  counted_when_result(const counted_when_result&) = delete;
  counted_when_result(counted_when_result&& other) noexcept : moves_(other.moves_), value_(other.value_) {
    ++*moves_;
  }
};

void test_when_all_result_extraction() {
  using state_type = detail::when_all_state<void, counted_when_result, void, counted_when_result, void>;
  using result_type = std::tuple<counted_when_result, counted_when_result>;
  auto state = detail::make_shared<state_type>();
  int first_moves = 0;
  int second_moves = 0;
  std::get<1>(state->results).emplace(first_moves, 42);
  std::get<3>(state->results).emplace(second_moves, 17);
  for (int i = 0; i < 5; ++i) {
    state->increment_completed();
  }
  detail::when_all_awaiter<state_type, result_type> waiter{state};
  ASSERT(waiter.await_ready());
  auto result = waiter.await_resume();
  ASSERT(std::get<0>(result).value_ == 42 && std::get<1>(result).value_ == 17);
  ASSERT(first_moves == 1 && second_moves == 1);
  ASSERT(!std::get<1>(state->results) && !std::get<3>(state->results));

  static_assert(std::is_same_v<decltype(when_all()), async<std::tuple<>>>);
  static_assert(std::is_same_v<decltype(when_all(std::declval<async<void>>())), async<std::tuple<>>>);
  static_assert(
      std::is_same_v<decltype(when_all(std::declval<async<void>>(), std::declval<async<std::tuple<int, int>>>())), async<std::tuple<int, int>>>);
}

#ifndef CORO_SINGLE_THREAD
void test_when_all_result_publication([[maybe_unused]] bool fail) {
  for (int iteration = 0; iteration < 100; ++iteration) {
    using state_type = detail::when_all_state<int, int>;
    auto state = std::make_shared<state_type>();
    detail::when_all_awaiter<state_type, std::tuple<int, int>> waiter{state};
    std::thread first([state] {
      std::optional<int> result{42};
      state->template set_result<0>(result);
    });
    std::thread second([state, fail] {
#ifndef CORO_DISABLE_EXCEPTION
      if (fail) {
        state->set_exception(std::make_exception_ptr(std::runtime_error("published error")));
        return;
      }
#else
      (void)fail;
#endif
      std::optional<int> result{17};
      state->template set_result<1>(result);
    });
    while (!waiter.await_ready()) {
      std::this_thread::yield();
    }
    // Consume before joining: readiness must publish both writers' non-atomic results.
#ifndef CORO_DISABLE_EXCEPTION
    bool caught = false;
    try {
#endif
      auto values = waiter.await_resume();
      ASSERT(std::get<0>(values) == 42 && std::get<1>(values) == 17);
#ifndef CORO_DISABLE_EXCEPTION
    } catch (const std::runtime_error& error) {
      ASSERT(std::string_view(error.what()) == "published error");
      caught = true;
    }
    ASSERT(caught == fail);
#endif
    first.join();
    second.join();
  }
}
#endif

#ifndef CORO_DISABLE_EXCEPTION
struct extraction_failure_value {
  std::shared_ptr<int> token_;
  bool fail_;

  extraction_failure_value(std::shared_ptr<int> token, bool fail) : token_(std::move(token)), fail_(fail) {}
  extraction_failure_value(const extraction_failure_value&) = delete;
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ == 15 && defined(__SANITIZE_THREAD__)
  // GCC 15 with TSan misdiagnoses the disengaged optional's payload during emplace.
  [[gnu::noinline]] ~extraction_failure_value() = default;
#endif
  extraction_failure_value(extraction_failure_value&& other) : fail_(other.fail_) {
    if (fail_) {
      throw std::runtime_error("extraction failed");
    }
    token_ = std::move(other.token_);
  }
};

void test_when_all_extraction_failure_cleanup() {
  for (bool fail_first : {false, true}) {
    using state_type = detail::when_all_state<extraction_failure_value, void, extraction_failure_value>;
    using result_type = std::tuple<extraction_failure_value, extraction_failure_value>;
    auto token = std::make_shared<int>(42);
    auto state = detail::make_shared<state_type>();
    std::get<0>(state->results).emplace(token, fail_first);
    std::get<2>(state->results).emplace(token, !fail_first);
    for (int i = 0; i < 3; ++i) {
      state->increment_completed();
    }
    detail::when_all_awaiter<state_type, result_type> waiter{state};
    ASSERT(waiter.await_ready());
    bool caught = false;
    try {
      (void)waiter.await_resume();
    } catch (const std::runtime_error& error) {
      ASSERT(std::string_view(error.what()) == "extraction failed");
      caught = true;
    }
    ASSERT(caught);
    ASSERT(token.use_count() == 1);
    ASSERT(!std::get<0>(state->results) && !std::get<2>(state->results));
  }
}
#endif

using all_lock_state = detail::when_all_state<int>;
using any_lock_state = detail::when_any_state<int>;
using any_void_lock_state = detail::when_any_state<void>;
static_assert(!noexcept(std::declval<detail::when_all_awaiter<all_lock_state, std::tuple<>>&>().await_suspend(std::noop_coroutine())));
static_assert(!noexcept(std::declval<detail::when_all_awaiter<all_lock_state, std::tuple<int, int>>&>().await_suspend(std::noop_coroutine())));
static_assert(!noexcept(std::declval<detail::when_all_awaiter<all_lock_state, int>&>().await_suspend(std::noop_coroutine())));
static_assert(
    !noexcept(std::declval<detail::when_any_awaiter<any_lock_state, detail::when_any_result<int>, int>&>().await_suspend(std::noop_coroutine())));
static_assert(!noexcept(
    std::declval<detail::when_any_awaiter<any_void_lock_state, detail::when_any_result<void>, void>&>().await_suspend(std::noop_coroutine())));

using nested_when_executor = test_helpers::depth_tracking_executor;

template <bool ANY, typename T, bool VECTOR>
async<T> nested_when_task(int depth, bool delayed, bool fail, std::shared_ptr<int> frame_token) {
  if (depth == 0) {
    if (delayed) {
      co_await sleep(0ms);
    }
#ifndef CORO_DISABLE_EXCEPTION
    if (fail) {
      throw std::runtime_error("nested child failed");
    }
#endif
    if constexpr (std::is_void_v<T>) {
      co_return;
    } else {
      co_return 42;
    }
  }
  auto child = nested_when_task<ANY, T, VECTOR>(depth - 1, delayed, fail, frame_token);
  if constexpr (VECTOR) {
    std::vector<async<T>> tasks;
    tasks.push_back(std::move(child));
    if constexpr (ANY) {
      auto result = co_await when_any(std::move(tasks));
      if constexpr (std::is_void_v<T>) {
        ASSERT(result == 0);
      } else {
        ASSERT(result.first == 0);
        co_return result.second;
      }
    } else if constexpr (std::is_void_v<T>) {
      co_await when_all(std::move(tasks));
    } else {
      auto results = co_await when_all(std::move(tasks));
      co_return results.front();
    }
  } else if constexpr (ANY) {
    auto result = co_await when_any(std::move(child));
    ASSERT(result.index == 0);
    if constexpr (!std::is_void_v<T>) {
      co_return result.template get<0>();
    }
  } else {
    if constexpr (std::is_void_v<T>) {
      co_await when_all(std::move(child));
    } else {
      co_return co_await when_all(std::move(child));
    }
  }
}

template <bool ANY, typename T, bool VECTOR>
async<void> await_nested_when(bool delayed, bool fail, std::shared_ptr<int> frame_token) {
#ifndef CORO_DISABLE_EXCEPTION
  bool caught = false;
  try {
#endif
    if constexpr (std::is_void_v<T>) {
      co_await nested_when_task<ANY, T, VECTOR>(128, delayed, fail, frame_token);
    } else {
      ASSERT((co_await nested_when_task<ANY, T, VECTOR>(128, delayed, fail, frame_token)) == 42);
    }
#ifndef CORO_DISABLE_EXCEPTION
  } catch (const std::runtime_error& error) {
    ASSERT(std::string_view(error.what()) == "nested child failed");
    caught = true;
  }
  ASSERT(caught == fail);
#endif
}

template <bool ANY, typename T, bool VECTOR = false>
void test_nested_when() {
  for (bool delayed : {false, true}) {
    for (bool fail : {false, true}) {
#ifdef CORO_DISABLE_EXCEPTION
      if (fail) {
        continue;
      }
#endif
      nested_when_executor executor;
      auto frame_token = std::make_shared<int>(0);
      bool completed = false;
      await_nested_when<ANY, T, VECTOR>(delayed, fail, frame_token).detach(executor, [&] {
        completed = true;
      });
      for (int attempt = 0; !completed && attempt < 10000; ++attempt) {
        executor.poll_one();
      }
      ASSERT(completed);
      ASSERT(executor.max_depth <= 8);
      ASSERT(frame_token.use_count() == 1);
      check_coro_leak();
    }
  }
}

#ifndef CORO_DISABLE_EXCEPTION
template <typename T>
void test_empty_when_any() {
  auto result = when_any(std::vector<async<T>>{});
  ASSERT(!result.await_ready());
  result.current_coro_handle_.resume();
  ASSERT(result.await_ready());
  try {
    (void)result.await_resume();
    ASSERT(false);
  } catch (const std::invalid_argument&) {
  }
}

struct rejected_when_executor : executor_poll {
  bool reject_next_post = false;

  void post(std::function<void()> task) override {
    if (std::exchange(reject_next_post, false)) {
      throw std::bad_alloc();
    }
    executor_poll::post(std::move(task));
  }
};

async<int> when_launch_probe(bool& started, std::shared_ptr<int> frame_token) {
  started = true;
  co_return *frame_token;
}

template <bool ANY>
async<void> await_rejected_when_launch(rejected_when_executor& executor, bool& completed) {
  auto frame_token = std::make_shared<int>(42);
  bool started = false;
  for (bool use_vector : {false, true}) {
    executor.reject_next_post = true;
    try {
      if (use_vector) {
        std::vector<async<int>> tasks;
        tasks.push_back(when_launch_probe(started, frame_token));
        if constexpr (ANY) {
          co_await when_any(std::move(tasks));
        } else {
          co_await when_all(std::move(tasks));
        }
      } else if constexpr (ANY) {
        co_await when_any(when_launch_probe(started, frame_token));
      } else {
        co_await when_all(when_launch_probe(started, frame_token));
      }
      ASSERT(false);
    } catch (const std::bad_alloc&) {
    }
    ASSERT(!started);
    ASSERT(frame_token.use_count() == 1);
  }
  // An empty combiner has no children to schedule.
  executor.reject_next_post = true;
  co_await when_all();
  co_await when_all(std::vector<async<int>>{});
  ASSERT(executor.reject_next_post);
  executor.reject_next_post = false;
  completed = true;
}

struct partial_reject_when_executor : executor_poll {
  int reject_dispatch_at = 0;
  int dispatch_calls = 0;

  void dispatch(std::function<void()> task) override {
    if (++dispatch_calls == reject_dispatch_at) {
      throw std::bad_alloc();
    }
    executor_poll::dispatch(std::move(task));
  }
};

async<int> when_any_immediate_value(int value) {
  co_return value;
}

async<int> when_any_waiting_value(event_st& gate, int value) {
  co_await gate.wait();
  co_return value;
}

async<void> await_when_any_partial_launch_failure(partial_reject_when_executor& executor, bool first_completes_sync, bool& completed) {
  event_st gate;
  executor.dispatch_calls = 0;
  executor.reject_dispatch_at = 2;  // First child launches, second child's dispatch fails.
  if (first_completes_sync) {
    auto res = co_await when_any(when_any_immediate_value(77), when_any_waiting_value(gate, 88));
    ASSERT(res.index == 0);
    ASSERT(res.get<0>() == 77);
  } else {
    bool caught = false;
    try {
      (void)co_await when_any(when_any_waiting_value(gate, 77), when_any_immediate_value(88));
    } catch (const std::bad_alloc&) {
      caught = true;
    }
    ASSERT(caught);
    gate.set();
  }
  completed = true;
}

void test_when_any_partial_launch_failure() {
  for (bool first_completes_sync : {true, false}) {
    partial_reject_when_executor executor;
    bool completed = false;
    spawn(executor, await_when_any_partial_launch_failure(executor, first_completes_sync, completed));
    while (executor.poll_one() > 0) {
    }
    ASSERT(completed);
    check_coro_leak();
  }
}

template <bool ANY>
void test_rejected_when_launch() {
  rejected_when_executor executor;
  bool completed = false;
  spawn(executor, await_rejected_when_launch<ANY>(executor, completed));
  for (int attempt = 0; !completed && attempt < 100; ++attempt) {
    executor.poll_one();
  }
  ASSERT(completed);
  check_coro_leak();
}
#endif

struct reentrant_result_state {
  channel<int> signal;
  bool close_on_move = false;
  bool throw_on_move = false;
  int live = 0;
};

struct reentrant_result {
  reentrant_result_state* state;
  int generation = 0;

  explicit reentrant_result(reentrant_result_state& result_state) : state(&result_state) {
    ++state->live;
  }
  reentrant_result(const reentrant_result&) = delete;
  reentrant_result(reentrant_result&& other) : state(other.state), generation(other.generation + 1) {
    // The fourth move stores the wrapper's result in the combiner's shared state.
    if (state->close_on_move && generation == 4) {
      state->signal.close();
    }
#ifndef CORO_DISABLE_EXCEPTION
    if (state->throw_on_move && generation == 4) {
      throw std::runtime_error("reentrant result storage failed");
    }
#endif
    ++state->live;
  }
  ~reentrant_result() {
    --state->live;
    // The wrapper releases its moved-from result before publishing completion.
    if (!state->close_on_move && generation == 3) {
      state->signal.close();
    }
  }
};

async<void> wait_for_reentrant_signal(channel<int>& signal) {
  ASSERT(!(co_await signal.recv()));
}

async<reentrant_result> make_reentrant_result(reentrant_result_state& state, bool delayed) {
  if (delayed) {
    co_await sleep(0ms);
  }
  co_return reentrant_result{state};
}

async<void> await_reentrant_result(reentrant_result_state& state, bool delayed) {
  auto result = co_await when_all(wait_for_reentrant_signal(state.signal), make_reentrant_result(state, delayed));
  ASSERT(result.state == &state);
  ASSERT(state.signal.is_closed());
}

async<void> await_reentrant_any_result(reentrant_result_state& state, bool delayed) {
#ifndef CORO_DISABLE_EXCEPTION
  bool caught = false;
  try {
#endif
    auto result = co_await when_any(wait_for_reentrant_signal(state.signal), make_reentrant_result(state, delayed));
    ASSERT(result.index == 1);
    ASSERT(result.get<1>().state == &state);
#ifndef CORO_DISABLE_EXCEPTION
  } catch (const std::runtime_error& error) {
    ASSERT(std::string_view(error.what()) == "reentrant result storage failed");
    caught = true;
  }
  ASSERT(caught == state.throw_on_move);
#endif
  ASSERT(state.signal.is_closed());
}

void run_reentrant_test(async<void> task) {
  executor_loop executor;
  std::atomic<bool> completed{false};
  task.detach(executor, [&] {
    completed.store(true, std::memory_order_release);
    // Closing the signal queues the losing branch; finish it before stopping.
    executor.post([&executor] {
      executor.stop();
    });
  });
  std::thread worker([&executor] {
    executor.run_loop();
  });
  ASSERT(test_helpers::wait_until_sync([&] {
    return completed.load(std::memory_order_acquire);
  }));
  worker.join();
  check_coro_leak();
}

#ifndef CORO_DISABLE_EXCEPTION
struct reentrant_error {
  channel<int>* signal;
  ~reentrant_error() {
    signal->close();
  }
};

async<void> first_reentrant_error() {
  throw std::runtime_error("first completion error");
  co_return;
}

async<void> losing_reentrant_error(channel<int>& signal, bool delayed) {
  if (delayed) {
    co_await sleep(0ms);
  }
  throw reentrant_error{&signal};
}

async<void> await_reentrant_error(channel<int>& signal, bool delayed) {
  bool caught = false;
  try {
    co_await when_all(first_reentrant_error(), wait_for_reentrant_signal(signal), losing_reentrant_error(signal, delayed));
  } catch (const std::runtime_error& error) {
    ASSERT(std::string_view(error.what()) == "first completion error");
    caught = true;
  }
  ASSERT(caught);
  ASSERT(signal.is_closed());
}
#endif

void test_when_all_reentrant_completion() {
  for (bool delayed : {false, true}) {
    for (bool close_on_move : {false, true}) {
      LOG("when_all reentrant result: move=%d delayed=%d", close_on_move, delayed);
      reentrant_result_state state;
      state.close_on_move = close_on_move;
      run_reentrant_test(await_reentrant_result(state, delayed));
      ASSERT(state.live == 0);
    }
#ifndef CORO_DISABLE_EXCEPTION
    LOG("when_all reentrant error: delayed=%d", delayed);
    channel<int> signal;
    run_reentrant_test(await_reentrant_error(signal, delayed));
#endif
  }
}

void test_when_any_reentrant_completion() {
  for (bool delayed : {false, true}) {
    for (bool close_on_move : {false, true}) {
      LOG("when_any reentrant result: move=%d delayed=%d", close_on_move, delayed);
      reentrant_result_state state;
      state.close_on_move = close_on_move;
      run_reentrant_test(await_reentrant_any_result(state, delayed));
      ASSERT(state.live == 0);
#ifndef CORO_DISABLE_EXCEPTION
      reentrant_result_state throwing_state;
      throwing_state.close_on_move = close_on_move;
      throwing_state.throw_on_move = true;
      run_reentrant_test(await_reentrant_any_result(throwing_state, delayed));
      ASSERT(throwing_state.live == 0);
#endif
    }
  }
}

// Moving the winner into shared storage can synchronously finish a sibling.
struct reentrant_vector_value {
  std::function<void()> on_move;

  explicit reentrant_vector_value(std::function<void()> action = {}) : on_move(std::move(action)) {}
  reentrant_vector_value(reentrant_vector_value&& other) {
    if (other.on_move) {
      other.on_move();
    }
  }
};

void test_when_any_vector_reentrancy([[maybe_unused]] bool fail) {
  auto state = detail::make_shared<detail::when_any_vector_state<reentrant_vector_value>>();
  detail::when_any_vector_awaiter<reentrant_vector_value> waiter{state};
  auto finish_sibling = [&] {
    ASSERT(!state->try_store(reentrant_vector_value{}));
    ASSERT(!waiter.await_ready());
#ifndef CORO_DISABLE_EXCEPTION
    if (fail) {
      throw std::runtime_error("moving winner");
    }
#endif
  };
  ASSERT(state->try_store(reentrant_vector_value{finish_sibling}));
  state->publish_completion();
  ASSERT(waiter.await_ready());
#ifndef CORO_DISABLE_EXCEPTION
  if (fail) {
    try {
      (void)waiter.await_resume();
      ASSERT(false);
    } catch (const std::runtime_error& error) {
      ASSERT(std::string_view(error.what()) == "moving winner");
    }
    return;
  }
#endif
  ASSERT(waiter.await_resume().first == 0);
  ASSERT(!state->result);
}

// Hold the winning result's move constructor open while the parent checks readiness.
#ifndef CORO_SINGLE_THREAD
struct publication_value {
  std::atomic<bool>* entered;
  std::atomic<bool>* release;
  int value;

  publication_value(std::atomic<bool>& entered_flag, std::atomic<bool>& release_flag, int v)
      : entered(&entered_flag), release(&release_flag), value(v) {}

  publication_value(publication_value&& other) noexcept : entered(other.entered), release(other.release), value(other.value) {
    entered->store(true, std::memory_order_release);
    while (!release->load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  }

  publication_value(const publication_value&) = delete;
};

void test_when_any_result_publication() {
  using state_type = detail::when_any_state<int, publication_value>;
  using result_type = detail::when_any_result<int, publication_value>;
  auto state = std::make_shared<state_type>();
  detail::when_any_awaiter<state_type, result_type, int, publication_value> waiter{state};
  std::atomic<bool> entered{false};
  std::atomic<bool> release{false};
  std::optional<publication_value> value{std::in_place, entered, release, 42};

  std::thread writer([&] {
    state->template set_result<1>(value);
  });
  while (!entered.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  bool ready_before_result = waiter.await_ready();
  // Other completions must neither block on the user's move nor replace the claimed result.
  std::optional<int> losing_value{17};
  state->template set_result<0>(losing_value);
#ifndef CORO_DISABLE_EXCEPTION
  state->set_exception(std::make_exception_ptr(std::runtime_error("losing completion")));
#endif
  ASSERT(!waiter.await_ready());
  release.store(true, std::memory_order_release);
  writer.join();

  ASSERT(!ready_before_result);
  ASSERT(waiter.await_ready());
  auto result = waiter.await_resume();
  ASSERT(result.index == 1);
  ASSERT(result.template get<1>().value == 42);
  LOG("when_any result publication test: PASSED");
}
#endif

async<int> gated_value_task(int value, event_st& gate, wait_group_st& done, int& completed) {
  co_await gate;
  ++completed;
  done.done();
  co_return value;
}

async<void> gated_void_task(event_st& gate, wait_group_st& done, int& completed) {
  co_await gate;
  ++completed;
  done.done();
}

async<int> yield_value_task(int value, int yields = 1) {
  for (int i = 0; i < yields; ++i) {
    co_await sleep(0ms);
  }
  co_return value;
}

async<void> yield_void_task(int yields, int& completed) {
  for (int i = 0; i < yields; ++i) {
    co_await sleep(0ms);
  }
  ++completed;
}

async<int> immediate_value_task(int value) {
  co_return value;
}

async<void> immediate_void_task(int& marker, int bit) {
  marker |= bit;
  co_return;
}

// Test when_all with multiple tasks returning values
async<void> test_when_all_values() {
  LOG("=== Testing when_all with value-returning tasks ===");
  auto [r1, r2, r3] = co_await when_all(yield_value_task(1, 3), yield_value_task(2, 1), yield_value_task(3, 2));
  ASSERT(r1 == 1 && r2 == 2 && r3 == 3);
  LOG("when_all values test: PASSED");
}

// Test when_all with void tasks
async<void> test_when_all_void() {
  LOG("=== Testing when_all with void tasks ===");
  int completed = 0;
  co_await when_all(yield_void_task(2, completed), yield_void_task(1, completed), yield_void_task(3, completed));
  ASSERT(completed == 3);
  LOG("when_all void test: PASSED");
}

// Test when_any with multiple tasks (deterministic gate, no timing races)
async<void> test_when_any_values() {
  LOG("=== Testing when_any with value-returning tasks ===");
  event_st losers_gate;
  wait_group_st losers_done;
  losers_done.add(2);
  int completed = 0;

  auto winner = [](int& cnt) -> async<int> {
    co_await sleep(0ms);
    ++cnt;
    co_return 2;
  };

  auto result = co_await when_any(gated_value_task(1, losers_gate, losers_done, completed), winner(completed),
                                  gated_value_task(3, losers_gate, losers_done, completed));

  ASSERT(result.index == 1);
  ASSERT(result.template get<1>() == 2);
  ASSERT(completed == 1);

  losers_gate.set();
  co_await losers_done;
  ASSERT(completed == 3);
  LOG("when_any values test: PASSED");
}

// Test when_any with void tasks
async<void> test_when_any_void() {
  LOG("=== Testing when_any with void tasks ===");
  event_st losers_gate;
  wait_group_st losers_done;
  losers_done.add(2);
  int completed = 0;

  auto winner = [](int& cnt) -> async<void> {
    co_await sleep(0ms);
    ++cnt;
  };

  auto result = co_await when_any(gated_void_task(losers_gate, losers_done, completed), winner(completed),
                                  gated_void_task(losers_gate, losers_done, completed));

  ASSERT(result.index == 1);
  ASSERT(completed == 1);

  losers_gate.set();
  co_await losers_done;
  ASSERT(completed == 3);
  LOG("when_any void test: PASSED");
}

// Test when_all with mixed types (int, void, int)
async<void> test_when_all_mixed_types() {
  LOG("=== Testing when_all with mixed types (int, void, int) ===");
  int completed = 0;
  auto [r1, r2] = co_await when_all(yield_value_task(42, 2), yield_void_task(1, completed), yield_value_task(99, 3));
  ASSERT(completed == 1);
  ASSERT(r1 == 42 && r2 == 99);
  LOG("when_all mixed types test: PASSED");
}

// Test when_all with mixed types (void, int, void)
async<void> test_when_all_mixed_types2() {
  LOG("=== Testing when_all with mixed types (void, int, void) ===");
  int completed = 0;
  auto result = co_await when_all(yield_void_task(2, completed), yield_value_task(123, 3), yield_void_task(1, completed));
  ASSERT(completed == 2);
  ASSERT(result == 123);
  LOG("when_all mixed types test 2: PASSED");
}

// Test when_any with mixed types
async<void> test_when_any_mixed_types() {
  LOG("=== Testing when_any with mixed types (int, void, int) ===");
  event_st losers_gate;
  wait_group_st losers_done;
  losers_done.add(2);
  int completed = 0;

  auto winner = [](int& cnt) -> async<void> {
    co_await sleep(0ms);
    ++cnt;
  };

  auto result = co_await when_any(gated_value_task(100, losers_gate, losers_done, completed), winner(completed),
                                  gated_value_task(200, losers_gate, losers_done, completed));

  ASSERT(result.index == 1);
  ASSERT(completed == 1);

  losers_gate.set();
  co_await losers_done;
  ASSERT(completed == 3);
  LOG("when_any mixed types test: PASSED");
}

async<void> test_when_all_immediate_completion() {
  LOG("=== Testing when_all with immediately-completed tasks ===");

  int marker = 0;
  auto [r1, r2] = co_await when_all(immediate_value_task(10), immediate_void_task(marker, 1), immediate_value_task(20));
  ASSERT(r1 == 10 && r2 == 20 && marker == 1);
  LOG("when_all immediate completion test: PASSED");
}

async<void> test_when_all_empty_completion() {
  LOG("=== Testing when_all with no tasks ===");
  auto results = co_await when_all();
  static_assert(std::is_same_v<decltype(results), std::tuple<>>);
  (void)results;
  LOG("when_all empty completion test: PASSED");
}

async<void> test_when_any_immediate_completion() {
  LOG("=== Testing when_any with immediately-completed first task ===");
  event_st loser_gate;
  wait_group_st loser_done;
  loser_done.add(1);
  int completed = 0;

  auto result = co_await when_any(immediate_value_task(7), gated_value_task(8, loser_gate, loser_done, completed));

  ASSERT(result.index == 0);
  ASSERT(result.template get<0>() == 7);
  ASSERT(completed == 0);

  loser_gate.set();
  co_await loser_done;
  ASSERT(completed == 1);
  LOG("when_any immediate completion test: PASSED");
}

async<void> test_when_any_keeps_losers_running() {
  LOG("=== Testing when_any leaves slower tasks running ===");
  event_st losers_gate;
  wait_group_st losers_done;
  losers_done.add(2);
  int completed_sum = 0;

  auto winner = [](int& sum) -> async<int> {
    co_await sleep(0ms);
    sum += 1;
    co_return 1;
  };
  auto loser = [](int bit, event_st& gate, wait_group_st& done, int& sum) -> async<int> {
    co_await gate;
    sum += bit;
    done.done();
    co_return bit;
  };

  auto result =
      co_await when_any(winner(completed_sum), loser(2, losers_gate, losers_done, completed_sum), loser(4, losers_gate, losers_done, completed_sum));

  ASSERT(result.index == 0);
  ASSERT(result.template get<0>() == 1);
  ASSERT(completed_sum == 1);

  losers_gate.set();
  co_await losers_done;
  ASSERT(completed_sum == 7);
  LOG("when_any slower tasks running test: PASSED");
}

#ifndef CORO_DISABLE_EXCEPTION

// Test when_all with exception (one task throws; when_all must still await slower siblings)
async<void> test_when_all_exception() {
  LOG("=== Testing when_all with exception ===");
  event_st threw;
  int completed = 0;

  auto slow_ok = [](int value, event_st& signal, int& cnt) -> async<int> {
    co_await signal;
    co_await sleep(0ms);
    ++cnt;
    co_return value;
  };
  auto thrower = [](event_st& signal, int& cnt) -> async<int> {
    co_await sleep(0ms);
    ++cnt;
    signal.set();
    throw std::runtime_error("Task 2 failed");
    co_return 2;
  };

  bool exception_caught = false;
  std::string exception_msg;
  try {
    co_await when_all(slow_ok(1, threw, completed), thrower(threw, completed), slow_ok(3, threw, completed));
    ASSERT(false && "when_all should have thrown exception");
  } catch (const std::runtime_error& e) {
    exception_msg = e.what();
    exception_caught = true;
  }

  ASSERT(exception_caught);
  ASSERT(exception_msg.find("Task 2") != std::string::npos);
  ASSERT(completed == 3);
  LOG("when_all exception test: PASSED");
}

// Test when_all with void tasks and exception
async<void> test_when_all_void_exception() {
  LOG("=== Testing when_all with void tasks and exception ===");
  event_st threw;
  int completed = 0;

  auto slow_ok = [](event_st& signal, int& cnt) -> async<void> {
    co_await signal;
    co_await sleep(0ms);
    ++cnt;
  };
  auto thrower = [](event_st& signal, int& cnt) -> async<void> {
    co_await sleep(0ms);
    ++cnt;
    signal.set();
    throw std::runtime_error("Task B failed");
  };

  bool exception_caught = false;
  std::string exception_msg;
  try {
    co_await when_all(slow_ok(threw, completed), thrower(threw, completed), slow_ok(threw, completed));
    ASSERT(false && "when_all should have thrown exception");
  } catch (const std::runtime_error& e) {
    exception_msg = e.what();
    exception_caught = true;
  }

  ASSERT(exception_caught);
  ASSERT(exception_msg.find("Task B") != std::string::npos);
  ASSERT(completed == 3);
  LOG("when_all void exception test: PASSED");
}

// Test when_all with mixed types and exception
async<void> test_when_all_mixed_exception() {
  LOG("=== Testing when_all with mixed types and exception ===");
  event_st threw;
  int completed = 0;

  auto slow_void = [](event_st& signal, int& cnt) -> async<void> {
    co_await signal;
    co_await sleep(0ms);
    ++cnt;
  };
  auto thrower = [](event_st& signal, int& cnt) -> async<int> {
    co_await sleep(0ms);
    ++cnt;
    signal.set();
    throw std::runtime_error("Task 123 failed");
    co_return 123;
  };

  bool exception_caught = false;
  std::string exception_msg;
  try {
    [[maybe_unused]] auto result = co_await when_all(slow_void(threw, completed), thrower(threw, completed), slow_void(threw, completed));
    ASSERT(false && "when_all should have thrown exception");
  } catch (const std::runtime_error& e) {
    exception_msg = e.what();
    exception_caught = true;
  }

  ASSERT(exception_caught);
  ASSERT(exception_msg.find("Task 123") != std::string::npos);
  ASSERT(completed == 3);
  LOG("when_all mixed exception test: PASSED");
}

// Test when_any with exception (first completed task throws)
async<void> test_when_any_exception_first() {
  LOG("=== Testing when_any with exception (first task throws) ===");
  event_st losers_gate;
  wait_group_st losers_done;
  losers_done.add(2);
  int completed = 0;

  auto winner_throws = [](int& cnt) -> async<int> {
    co_await sleep(0ms);
    ++cnt;
    throw std::runtime_error("Task 2 failed");
    co_return 2;
  };

  bool exception_caught = false;
  std::string exception_msg;
  try {
    [[maybe_unused]] auto result = co_await when_any(gated_value_task(1, losers_gate, losers_done, completed), winner_throws(completed),
                                                     gated_value_task(3, losers_gate, losers_done, completed));
    ASSERT(false && "when_any should have thrown exception");
  } catch (const std::runtime_error& e) {
    exception_msg = e.what();
    exception_caught = true;
  }

  ASSERT(exception_caught);
  ASSERT(exception_msg.find("Task 2") != std::string::npos);
  ASSERT(completed == 1);

  losers_gate.set();
  co_await losers_done;
  ASSERT(completed == 3);
  LOG("when_any exception first test: PASSED");
}

// Test when_any with exception (first completed task doesn't throw, losers throw later)
async<void> test_when_any_exception_later() {
  LOG("=== Testing when_any with exception (later task throws) ===");
  event_st losers_gate;
  wait_group_st losers_done;
  losers_done.add(2);
  int completed = 0;

  auto winner = [](int& cnt) -> async<int> {
    co_await sleep(0ms);
    ++cnt;
    co_return 2;
  };
  auto throwing_loser = [](int value, event_st& gate, wait_group_st& done, int& cnt) -> async<int> {
    co_await gate;
    ++cnt;
    done.done();
    throw std::runtime_error("Task " + std::to_string(value) + " failed");
    co_return value;
  };

  auto result = co_await when_any(throwing_loser(1, losers_gate, losers_done, completed), winner(completed),
                                  throwing_loser(3, losers_gate, losers_done, completed));

  ASSERT(result.index == 1);
  ASSERT(result.template get<1>() == 2);
  ASSERT(completed == 1);

  losers_gate.set();
  co_await losers_done;
  ASSERT(completed == 3);
  LOG("when_any exception later test: PASSED");
}

// Test when_any with void tasks and exception
async<void> test_when_any_void_exception() {
  LOG("=== Testing when_any with void tasks and exception ===");
  event_st losers_gate;
  wait_group_st losers_done;
  losers_done.add(2);
  int completed = 0;

  auto winner_throws = [](int& cnt) -> async<void> {
    co_await sleep(0ms);
    ++cnt;
    throw std::runtime_error("Task B failed");
  };

  bool exception_caught = false;
  std::string exception_msg;
  try {
    [[maybe_unused]] auto result = co_await when_any(gated_void_task(losers_gate, losers_done, completed), winner_throws(completed),
                                                     gated_void_task(losers_gate, losers_done, completed));
    ASSERT(false && "when_any should have thrown exception");
  } catch (const std::runtime_error& e) {
    exception_msg = e.what();
    exception_caught = true;
  }

  ASSERT(exception_caught);
  ASSERT(exception_msg.find("Task B") != std::string::npos);
  ASSERT(completed == 1);

  losers_gate.set();
  co_await losers_done;
  ASSERT(completed == 3);
  LOG("when_any void exception test: PASSED");
}

// Test when_all with multiple exceptions (first exception should be thrown)
async<void> test_when_all_multiple_exceptions() {
  LOG("=== Testing when_all with multiple exceptions ===");
  event_st first_threw;
  int completed = 0;

  auto first_thrower = [](event_st& signal, int& cnt) -> async<int> {
    co_await sleep(0ms);
    ++cnt;
    signal.set();
    throw std::runtime_error("Task 2 failed");
    co_return 2;
  };
  auto later_thrower = [](int id, event_st& signal, int& cnt) -> async<int> {
    co_await signal;
    co_await sleep(0ms);
    ++cnt;
    throw std::runtime_error("Task " + std::to_string(id) + " failed");
    co_return id;
  };

  bool exception_caught = false;
  std::string exception_msg;
  try {
    [[maybe_unused]] auto results =
        co_await when_all(later_thrower(1, first_threw, completed), first_thrower(first_threw, completed), later_thrower(3, first_threw, completed));
    ASSERT(false && "when_all should have thrown exception");
  } catch (const std::runtime_error& e) {
    exception_msg = e.what();
    exception_caught = true;
  }

  ASSERT(exception_caught);
  ASSERT(exception_msg.find("Task 2") != std::string::npos);
  ASSERT(completed == 3);
  LOG("when_all multiple exceptions test: PASSED");
}

#endif

// Exercise cooperative stop through a nested combiner, without timer ordering.
template <typename EVENT, typename GROUP>
async<void> stopped_when_branch(EVENT& stop, EVENT& ready, GROUP& finished, int& started, int& cleaned) {
  struct completion_guard {
    GROUP& finished;
    int& cleaned;
    ~completion_guard() {
      ++cleaned;
      finished.done();
    }
  } guard{finished, cleaned};
  if (++started == 2) {
    ready.set();
  }
  co_await stop.wait();
  ASSERT(stop.is_set());
}

template <typename EVENT>
async<int> stop_race_winner(EVENT& ready, bool fail) {
  co_await ready.wait();
#ifndef CORO_DISABLE_EXCEPTION
  if (fail) {
    throw std::runtime_error("stop race failed");
  }
#else
  (void)fail;
#endif
  co_return 42;
}

template <typename EVENT, typename GROUP>
async<void> await_cooperative_when_stop(bool fail) {
  EVENT stop;
  EVENT ready;
  GROUP finished;
  int started = 0;
  int cleaned = 0;
  finished.add(2);
#ifndef CORO_DISABLE_EXCEPTION
  bool caught = false;
  try {
#endif
    auto result = co_await when_any(stop_race_winner(ready, fail), when_all(stopped_when_branch(stop, ready, finished, started, cleaned),
                                                                            stopped_when_branch(stop, ready, finished, started, cleaned)));
    ASSERT(result.index == 0);
    ASSERT(result.template get<0>() == 42);
#ifndef CORO_DISABLE_EXCEPTION
  } catch (const std::runtime_error& error) {
    ASSERT(std::string_view(error.what()) == "stop race failed");
    caught = true;
  }
  ASSERT(caught == fail);
#endif
  ASSERT(started == 2);
  ASSERT(cleaned == 0);  // Neither success nor failure cancels the nested branches.
  stop.set();
  co_await finished.wait();
  ASSERT(cleaned == 2);
}

template <typename EVENT, typename GROUP>
void test_cooperative_when_stop(bool fail) {
  executor_poll executor;
  bool completed = false;
  await_cooperative_when_stop<EVENT, GROUP>(fail).detach(executor, [&] {
    completed = true;
  });
  // Drain the nested combiner's completion after the branch cleanup notifications.
  for (int attempt = 0; attempt < 100; ++attempt) {
    executor.poll_one();
  }
  ASSERT(completed);
  check_coro_leak();
}

async<void> run_all_tests() {
  co_await test_when_all_single_result_construction();
  co_await test_when_all_values();
  co_await test_when_all_void();
  co_await test_when_any_values();
  co_await test_when_any_void();
  co_await test_when_all_mixed_types();
  co_await test_when_all_mixed_types2();
  co_await test_when_any_mixed_types();
  co_await test_when_all_immediate_completion();
  co_await test_when_all_empty_completion();
  co_await test_when_any_immediate_completion();
  co_await test_when_any_keeps_losers_running();
  LOG("=== ALL TESTS PASSED ===");

#ifndef CORO_DISABLE_EXCEPTION
  // Run exception tests (only when exception support is enabled)
  co_await test_when_all_exception();
  co_await test_when_all_void_exception();
  co_await test_when_all_mixed_exception();
  co_await test_when_any_exception_first();
  co_await test_when_any_exception_later();
  co_await test_when_any_void_exception();
  co_await test_when_all_multiple_exceptions();

  LOG("=== ALL EXCEPTION TESTS PASSED ===");
#else
  LOG("=== ALL EXCEPTION TESTS SKIPPED ===");
#endif

  // Vector / dynamic-size when_all & when_any tests (deterministic, no timing races)
  {
    std::vector<async<int>> empty_ints;
    auto empty_res = co_await when_all(std::move(empty_ints));
    ASSERT(empty_res.empty());

    std::vector<async<void>> empty_voids;
    co_await when_all(std::move(empty_voids));

    std::vector<async<int>> int_tasks;
    for (int i = 0; i < 5; ++i) {
      int_tasks.push_back(yield_value_task(i * 10, 5 - i));
    }
    auto int_results = co_await when_all(std::move(int_tasks));
    ASSERT(int_results.size() == 5);
    for (size_t i = 0; i < 5; ++i) {
      ASSERT(int_results[i] == static_cast<int>(i) * 10);
    }

    // Move-only values in vector when_all
    std::vector<async<std::unique_ptr<int>>> move_tasks;
    for (int i = 1; i <= 3; ++i) {
      move_tasks.push_back([](int v) -> async<std::unique_ptr<int>> {
        co_await sleep(0ms);
        co_return std::make_unique<int>(v);
      }(i));
    }
    auto move_results = co_await when_all(std::move(move_tasks));
    ASSERT(move_results.size() == 3);
    ASSERT(*move_results[0] == 1 && *move_results[1] == 2 && *move_results[2] == 3);

    // Vector when_all<void>
    int void_done = 0;
    std::vector<async<void>> void_tasks;
    for (int i = 0; i < 4; ++i) {
      void_tasks.push_back([](int& cnt) -> async<void> {
        co_await sleep(0ms);
        ++cnt;
      }(void_done));
    }
    co_await when_all(std::move(void_tasks));
    ASSERT(void_done == 4);

    // Shared gate & wait_group to finish losing vector when_any tasks deterministically.
    event_st losers_gate;
    wait_group_st losers_done;
    int ignored_completed = 0;

    // Vector when_any<int>
    losers_done.add(2);
    std::vector<async<int>> any_ints;
    any_ints.push_back(gated_value_task(100, losers_gate, losers_done, ignored_completed));
    any_ints.push_back(yield_value_task(200, 1));
    any_ints.push_back(gated_value_task(300, losers_gate, losers_done, ignored_completed));
    auto [winner_idx, winner_val] = co_await when_any(std::move(any_ints));
    ASSERT(winner_idx == 1 && winner_val == 200);

    // Move-only vector when_any
    losers_done.add(1);
    std::vector<async<std::unique_ptr<int>>> any_moves;
    any_moves.push_back([](event_st& gate, wait_group_st& done) -> async<std::unique_ptr<int>> {
      co_await gate;
      done.done();
      co_return std::make_unique<int>(1);
    }(losers_gate, losers_done));
    any_moves.push_back([]() -> async<std::unique_ptr<int>> {
      co_await sleep(0ms);
      co_return std::make_unique<int>(2);
    }());
    auto move_result = co_await when_any(std::move(any_moves));
    ASSERT(move_result.first == 1 && move_result.second && *move_result.second == 2);

    // Vector when_any<void>
    losers_done.add(1);
    std::vector<async<void>> any_voids;
    any_voids.push_back(gated_void_task(losers_gate, losers_done, ignored_completed));
    int winner_completed = 0;
    any_voids.push_back(yield_void_task(1, winner_completed));
    size_t void_winner = co_await when_any(std::move(any_voids));
    ASSERT(void_winner == 1 && winner_completed == 1);

#ifndef CORO_DISABLE_EXCEPTION
    // Vector when_all exception propagation
    {
      std::vector<async<int>> err_tasks;
      err_tasks.push_back([]() -> async<int> {
        co_await sleep(0ms);
        throw std::runtime_error("vec when_all boom");
        co_return 1;
      }());
      err_tasks.push_back(yield_value_task(2, 2));
      bool caught = false;
      try {
        (void)co_await when_all(std::move(err_tasks));
      } catch (const std::runtime_error& e) {
        ASSERT(std::string(e.what()) == "vec when_all boom");
        caught = true;
      }
      ASSERT(caught);
    }

    // Vector when_any exception propagation
    {
      losers_done.add(1);
      std::vector<async<int>> err_any;
      err_any.push_back([]() -> async<int> {
        co_await sleep(0ms);
        throw std::runtime_error("vec when_any boom");
        co_return 1;
      }());
      err_any.push_back(gated_value_task(2, losers_gate, losers_done, ignored_completed));
      bool caught = false;
      try {
        (void)co_await when_any(std::move(err_any));
      } catch (const std::runtime_error& e) {
        ASSERT(std::string(e.what()) == "vec when_any boom");
        caught = true;
      }
      ASSERT(caught);
    }
#endif

    losers_gate.set();
    co_await losers_done;
  }
}

int main() {
  atomic_state_test::run();
  test_when_all_result_extraction();
#ifndef CORO_SINGLE_THREAD
  test_when_all_result_publication(false);
#ifndef CORO_DISABLE_EXCEPTION
  test_when_all_result_publication(true);
#endif
#endif
#ifndef CORO_DISABLE_EXCEPTION
  test_when_all_extraction_failure_cleanup();
#endif
  LOG("when_all/when_any test init");
#ifndef CORO_DISABLE_EXCEPTION
  test_empty_when_any<void>();
  test_empty_when_any<int>();
  check_coro_leak();
  test_rejected_when_launch<false>();
  test_rejected_when_launch<true>();
  test_when_any_partial_launch_failure();
#endif
  test_nested_when<false, void>();
  test_nested_when<false, int>();
  test_nested_when<true, void>();
  test_nested_when<true, int>();
  test_nested_when<false, void, true>();
  test_nested_when<false, int, true>();
  test_nested_when<true, void, true>();
  test_nested_when<true, int, true>();
  test_when_all_reentrant_completion();
  test_when_any_vector_reentrancy(false);
#ifndef CORO_DISABLE_EXCEPTION
  test_when_any_vector_reentrancy(true);
#endif
  test_when_any_reentrant_completion();
#ifndef CORO_SINGLE_THREAD
  test_when_any_result_publication();
#endif
  test_cooperative_when_stop<event_st, wait_group_st>(false);
  test_cooperative_when_stop<event_mt, wait_group_mt>(false);
#ifndef CORO_DISABLE_EXCEPTION
  test_cooperative_when_stop<event_st, wait_group_st>(true);
  test_cooperative_when_stop<event_mt, wait_group_mt>(true);
#endif
  executor_loop executor;
  run_all_tests().detach(executor, [&] {
    executor.stop();
  });
  LOG("loop...");
  executor.run_loop();
  check_coro_leak();
  return 0;
}
