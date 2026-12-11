#pragma once

#include <array>
#include <atomic>
#include <cassert>
#include <coroutine>
#include <memory>
#include <mutex>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "coro/coro.hpp"
#include "coro/detail/atomic.hpp"
#include "coro/detail/resume.hpp"
#include "coro/dummy_mutex.hpp"

namespace coro {

// ============================================================================
// when_all implementation
// ============================================================================

namespace detail {

#ifdef CORO_SINGLE_THREAD
using when_mutex = dummy_mutex;
#else
using when_mutex = std::mutex;
#endif
using when_counter = atomic<size_t>;
using when_flag = atomic<bool>;

// Helper to extract awaitable result type
template <typename T>
struct is_awaitable : std::false_type {};

template <typename T>
struct is_awaitable<awaitable<T>> : std::true_type {};

template <typename T>
inline constexpr bool is_awaitable_v = is_awaitable<T>::value;

template <typename T>
struct awaitable_traits;

template <typename T>
struct awaitable_traits<awaitable<T>> {
  using type = T;
};

template <typename T>
using awaitable_result_t = typename awaitable_traits<T>::type;

// Helper to convert void to a placeholder type
struct void_placeholder {};

template <typename T>
struct void_to_placeholder {
  using type = T;
};

template <>
struct void_to_placeholder<void> {
  using type = void_placeholder;
};

template <typename T>
using void_to_placeholder_t = typename void_to_placeholder<T>::type;

template <typename T>
struct when_all_storage {
  using type = std::optional<T>;
};

template <>
struct when_all_storage<void> {
  using type = void_placeholder;
};

template <typename T>
using when_all_storage_t = typename when_all_storage<T>::type;

// Compute the non-void positions once; use them for both the return type and extraction.
template <typename... Ts>
struct when_all_results {
  static constexpr auto indices = [] {
    constexpr std::array<bool, sizeof...(Ts)> present{!std::is_void_v<Ts>...};
    std::array<size_t, (size_t{0} + ... + size_t{!std::is_void_v<Ts>})> selected{};
    size_t count = 0;
    for (size_t i = 0; i < present.size(); ++i) {
      if (present[i]) {
        selected[count++] = i;
      }
    }
    return selected;
  }();

  template <size_t... Is>
  static auto select_indices(std::index_sequence<Is...>) -> std::index_sequence<indices[Is]...>;
  using index_type = decltype(select_indices(std::make_index_sequence<indices.size()>{}));

  template <size_t... Is>
  static auto select_types(std::index_sequence<Is...>) -> std::tuple<std::tuple_element_t<Is, std::tuple<Ts...>>...>;
  using tuple_type = decltype(select_types(index_type{}));
};

// Storage for when_all results
template <typename... Ts>
struct when_all_state {
  using result_indices = typename when_all_results<Ts...>::index_type;
  std::tuple<when_all_storage_t<Ts>...> results;
  when_counter completed_count{0};
  size_t total_count = sizeof...(Ts);
  std::coroutine_handle<> parent_handle;
  executor* parent_exec = nullptr;
#ifdef CORO_DEBUG_ASYNC_STACK
  std::uint64_t debug_parent_id_ = 0;
#endif
  mutable when_mutex mtx;  // Mutex to protect shared state access
#ifndef CORO_DISABLE_EXCEPTION
  bool exception_set = false;
  std::exception_ptr exception;  // Add exception support
#endif

  // Release stored values before returning or propagating an extraction error to the caller.
  struct result_cleanup {
    when_all_state* state_;

    ~result_cleanup() {
      std::apply(
          [](auto&... values) {
            (clear(values), ...);
          },
          state_->results);
    }

    template <typename T>
    static void clear(std::optional<T>& value) noexcept {
      value.reset();
    }
    static void clear(void_placeholder&) noexcept {}
  };

#ifndef CORO_DISABLE_EXCEPTION
  void set_exception(std::exception_ptr ex) {
    {
      std::lock_guard<when_mutex> lock(mtx);
      if (!std::exchange(exception_set, true)) {
        exception = std::move(ex);
      }
    }
    // A discarded exception's destructor may complete a sibling inline.
    ex = nullptr;
    increment_completed();
  }
#endif

  template <size_t Index, typename T>
  void set_result(std::optional<T>& value) {
    // Each child owns one result slot. User value operations may complete a sibling inline.
    std::get<Index>(results).emplace(std::move(*value));
    // A moved-from result can still have a destructor that refers to the parent's data.
    value.reset();
    increment_completed();
  }

  void increment_completed() {
    std::unique_lock<when_mutex> lock(mtx);
    // Writers are serialized by mtx. Publish their results to the lock-free readiness check.
    size_t count = completed_count.load(std::memory_order_relaxed) + 1;
    completed_count.store(count, std::memory_order_release);
    if (count == total_count) {
      if (parent_handle) {
        lock.unlock();
        detail::post_resume_via(parent_exec, parent_handle);
      }
    }
  }
};

// Individual task wrapper for when_all
template <size_t Index, typename T, typename State>
awaitable<void> when_all_task(awaitable<T> task, shared_ptr<State> state) {
#ifndef CORO_DISABLE_EXCEPTION
  std::exception_ptr failure;
  try {
#endif
    if constexpr (std::is_void_v<T>) {
      // Consume a temporary so the child's frame is released before notifying the parent.
      co_await awaitable<T>{std::move(task)};
      state->increment_completed();
    } else {
      std::optional<T> result{std::in_place, co_await awaitable<T>{std::move(task)}};
      state->template set_result<Index>(result);
    }
#ifndef CORO_DISABLE_EXCEPTION
  } catch (...) {
    failure = std::current_exception();
  }
  // End the catch before publishing, so it cannot retain the exception after the parent returns.
  if (failure) {
    state->set_exception(std::exchange(failure, {}));
  }
#endif
}

// Awaiter for getting executor
template <typename State>
struct when_all_init_state_awaiter {
  State* state_;

  bool await_ready() const noexcept {
    return false;
  }

  template <typename Promise>
  bool await_suspend(std::coroutine_handle<Promise> h) {
    // State is still private: initialize before posting the launch or starting any children.
    state_->parent_exec = h.promise().executor_;
#ifdef CORO_DEBUG_ASYNC_STACK
    state_->debug_parent_id_ = h.promise().debug_node_.id_;
#endif
    if (state_->parent_exec && state_->total_count != 0) {
      // Queue the launch so nested combiners cannot recursively dispatch their children.
      detail::post_resume_via(state_->parent_exec, h);
      return true;
    }
    return false;
  }

  void await_resume() noexcept {}
};

// One waiter handles empty, single-value and tuple results with the same publication protocol.
template <typename State, typename ResultType>
struct when_all_awaiter {
  shared_ptr<State> state_;

  bool await_ready() const noexcept {
    return state_->completed_count.load(std::memory_order_acquire) >= state_->total_count;
  }

  bool await_suspend(std::coroutine_handle<> h) {
    std::lock_guard<when_mutex> lock(state_->mtx);
    state_->parent_handle = h;
    return state_->completed_count.load(std::memory_order_relaxed) < state_->total_count;
  }

  ResultType await_resume() {
    typename State::result_cleanup cleanup{state_.get()};
#ifndef CORO_DISABLE_EXCEPTION
    if (auto error = std::exchange(state_->exception, {})) {
      std::rethrow_exception(error);
    }
#endif
    return extract(typename State::result_indices{});
  }

 private:
  template <size_t... Is>
  ResultType extract(std::index_sequence<Is...>) {
    assert((std::get<Is>(state_->results).has_value() && ...));
    if constexpr (sizeof...(Is) == 1) {
      // Preserve the child's type, including tuple and initializer-list-aware value types.
      return (std::move(*std::get<Is>(state_->results)), ...);
    } else {
      return ResultType{std::move(*std::get<Is>(state_->results))...};
    }
  }
};

// Check if all types are void
template <typename... Ts>
struct all_void : std::false_type {};

template <>
struct all_void<> : std::true_type {};

template <typename... Ts>
struct all_void<void, Ts...> : all_void<Ts...> {};

template <typename T, typename... Ts>
struct all_void<T, Ts...> : std::false_type {};

// A single non-void child returns its value directly; zero/multiple values return a tuple.
template <typename Tuple, size_t Size = std::tuple_size_v<Tuple>>
struct when_all_result_type_from_tuple {
  using type = Tuple;
};

template <typename Tuple>
struct when_all_result_type_from_tuple<Tuple, 1> {
  using type = std::tuple_element_t<0, Tuple>;
};

template <typename... Ts>
using when_all_result_type_t = typename when_all_result_type_from_tuple<typename when_all_results<Ts...>::tuple_type>::type;

// Helper for expanding parameter pack
template <typename... Awaitables, size_t... Is>
awaitable<when_all_result_type_t<awaitable_result_t<Awaitables>...>> when_all_impl(std::index_sequence<Is...>, Awaitables... awaitables) {
  if constexpr (sizeof...(Awaitables) == 0) {
    co_return std::tuple<>{};
  } else {
    using result_tuple = when_all_result_type_t<awaitable_result_t<Awaitables>...>;
    using state_type = when_all_state<awaitable_result_t<Awaitables>...>;
    auto state = make_shared<state_type>();

    // Init state from current coroutine context
    co_await when_all_init_state_awaiter<state_type>{state.get()};

    // Launch all tasks
#ifndef CORO_DISABLE_EXCEPTION
    size_t launched_count = 0;
    std::exception_ptr launch_failure;
#endif
    [[maybe_unused]] auto launch_task = [&]<size_t I, typename Aw>(executor* parent_exec, Aw& aw) {
      auto* exec = aw.get_executor() ? aw.get_executor() : parent_exec;
      assert(exec && "when_all requires an executor unless every child awaitable is already bound to one");
      auto task = when_all_task<I>(std::move(aw), state);
#ifdef CORO_DEBUG_ASYNC_STACK
      task.current_coro_handle_.promise().debug_node_.set_parent(state->debug_parent_id_);
#endif
      task.bind_executor(*exec).detach(*exec);
#ifndef CORO_DISABLE_EXCEPTION
      ++launched_count;
#endif
    };
#ifndef CORO_DISABLE_EXCEPTION
    try {
#endif
      (launch_task.template operator()<Is>(state->parent_exec, awaitables), ...);
#ifndef CORO_DISABLE_EXCEPTION
    } catch (...) {
      launch_failure = std::current_exception();
    }
    if (launch_failure) {
      {
        std::lock_guard<when_mutex> lock(state->mtx);
        // Count the failed launch as an error, then wait for the children already started.
        state->total_count = launched_count + 1;
      }
      state->set_exception(std::exchange(launch_failure, {}));
    }
#endif

    // Wait for all to complete
    co_return co_await when_all_awaiter<state_type, result_tuple>{std::move(state)};
  }
}

}  // namespace detail

// when_all: waits for all awaitables to complete and returns tuple of results
template <typename... Awaitables>
  requires(detail::is_awaitable_v<std::decay_t<Awaitables>> && ...)
auto when_all(Awaitables&&... awaitables) {
  return detail::when_all_impl<std::decay_t<Awaitables>...>(std::index_sequence_for<std::decay_t<Awaitables>...>{},
                                                            std::forward<Awaitables>(awaitables)...);
}

namespace detail {

template <typename T>
struct when_all_vector_state {
  using storage_type = std::conditional_t<std::is_void_v<T>, void_placeholder, std::vector<std::optional<T>>>;

  explicit when_all_vector_state(size_t count) : total_count(count) {
    if constexpr (!std::is_void_v<T>) {
      results.resize(count);
    }
  }

  storage_type results{};
  size_t completed_count{0};
  size_t total_count{0};
  std::coroutine_handle<> parent_handle{};
  executor* parent_exec = nullptr;
#ifdef CORO_DEBUG_ASYNC_STACK
  uint64_t debug_parent_id_ = 0;
#endif
  when_mutex mtx;
#ifndef CORO_DISABLE_EXCEPTION
  std::exception_ptr exception;
#endif
  bool completed = false;

  void finish_one(std::coroutine_handle<>& h, executor*& exec) {
    if (++completed_count == total_count) {
      completed = true;
      h = parent_handle;
      exec = parent_exec;
      parent_handle = {};
    }
  }

  template <typename U = T>
    requires(!std::is_void_v<U>)
  void set_value(size_t index, U&& val) {
    results[index].emplace(std::forward<U>(val));
    std::coroutine_handle<> h{};
    executor* exec = nullptr;
    {
      std::lock_guard<when_mutex> lock(mtx);
      finish_one(h, exec);
    }
    if (h) {
      resume_via(exec, h);
    }
  }

  void set_void() {
    std::coroutine_handle<> h{};
    executor* exec = nullptr;
    {
      std::lock_guard<when_mutex> lock(mtx);
      finish_one(h, exec);
    }
    if (h) {
      resume_via(exec, h);
    }
  }

#ifndef CORO_DISABLE_EXCEPTION
  void set_exception(std::exception_ptr ex) {
    std::coroutine_handle<> h{};
    executor* exec = nullptr;
    {
      std::lock_guard<when_mutex> lock(mtx);
      if (!exception) {
        exception = std::move(ex);
      }
      finish_one(h, exec);
    }
    if (h) {
      resume_via(exec, h);
    }
  }
#endif
};

template <typename T>
awaitable<void> when_all_vector_task(size_t index, awaitable<T> task, shared_ptr<when_all_vector_state<T>> state) {
#ifndef CORO_DISABLE_EXCEPTION
  std::exception_ptr failure;
  try {
#endif
    if constexpr (std::is_void_v<T>) {
      co_await std::move(task);
      state->set_void();
    } else {
      auto result = co_await std::move(task);
      state->set_value(index, std::move(result));
    }
#ifndef CORO_DISABLE_EXCEPTION
  } catch (...) {
    failure = std::current_exception();
  }
  if (failure) {
    state->set_exception(std::move(failure));
  }
#endif
}

template <typename T>
struct when_all_vector_awaiter {
  using return_type = std::conditional_t<std::is_void_v<T>, void, std::vector<T>>;

  shared_ptr<when_all_vector_state<T>> state;

  bool await_ready() const noexcept {
    std::lock_guard<when_mutex> lock(state->mtx);
    return state->completed;
  }

  template <typename Promise>
  bool await_suspend(std::coroutine_handle<Promise> h) noexcept {
    std::lock_guard<when_mutex> lock(state->mtx);
    if (state->completed) {
      return false;
    }
    state->parent_handle = h;
    return true;
  }

  return_type await_resume() {
#ifndef CORO_DISABLE_EXCEPTION
    if (state->exception) {
      auto error = std::exchange(state->exception, {});
      std::rethrow_exception(error);
    }
#endif
    if constexpr (!std::is_void_v<T>) {
      std::vector<T> out;
      out.reserve(state->results.size());
      for (auto& slot : state->results) {
        out.push_back(std::move(*slot));
      }
      return out;
    }
  }
};

template <typename T>
awaitable<std::conditional_t<std::is_void_v<T>, void, std::vector<T>>> when_all_vector_impl(std::vector<awaitable<T>> awaitables) {
  if (awaitables.empty()) {
    if constexpr (std::is_void_v<T>) {
      co_return;
    } else {
      co_return std::vector<T>{};
    }
  }

  auto state = make_shared<when_all_vector_state<T>>(awaitables.size());
  co_await when_all_init_state_awaiter<when_all_vector_state<T>>{state.get()};

#ifndef CORO_DISABLE_EXCEPTION
  size_t launched_count = 0;
  std::exception_ptr launch_failure;
  try {
#endif
    for (size_t i = 0; i < awaitables.size(); ++i) {
      auto& aw = awaitables[i];
      auto* exec = aw.get_executor() ? aw.get_executor() : state->parent_exec;
      assert(exec && "when_all requires an executor unless every child awaitable is already bound to one");
      auto task = when_all_vector_task<T>(i, std::move(aw), state);
#ifdef CORO_DEBUG_ASYNC_STACK
      task.current_coro_handle_.promise().debug_node_.set_parent(state->debug_parent_id_);
#endif
      task.bind_executor(*exec).detach(*exec);
#ifndef CORO_DISABLE_EXCEPTION
      ++launched_count;
#endif
    }
#ifndef CORO_DISABLE_EXCEPTION
  } catch (...) {
    launch_failure = std::current_exception();
  }
  if (launch_failure) {
    {
      std::lock_guard<when_mutex> lock(state->mtx);
      state->total_count = launched_count + 1;
    }
    state->set_exception(std::exchange(launch_failure, {}));
  }
#endif

  co_return co_await when_all_vector_awaiter<T>{std::move(state)};
}

}  // namespace detail

// when_all: waits for a dynamic list of awaitables and returns std::vector<T> (or void).
template <typename T>
auto when_all(std::vector<awaitable<T>> awaitables) {
  return detail::when_all_vector_impl<T>(std::move(awaitables));
}

// ============================================================================
// when_any implementation
// ============================================================================

namespace detail {

// State for when_any (base case with actual values)
template <bool AllVoid, typename... Ts>
struct when_any_state_impl {
  std::variant<std::monostate, void_to_placeholder_t<Ts>...> result;
  size_t completed_index = 0;
  when_flag completed{false};
  bool claimed = false;
  std::coroutine_handle<> parent_handle;
  executor* parent_exec = nullptr;
#ifdef CORO_DEBUG_ASYNC_STACK
  std::uint64_t debug_parent_id_ = 0;
#endif
  mutable when_mutex mtx;  // Mutex to protect shared state access
#ifndef CORO_DISABLE_EXCEPTION
  std::exception_ptr exception;  // Add exception support
#endif

  // Other branches can keep this state alive after the winning result has been consumed.
  struct result_cleanup {
    when_any_state_impl* state_;

    ~result_cleanup() {
      state_->result.template emplace<0>();
    }
  };

  bool try_claim() {
    std::lock_guard<when_mutex> lock(mtx);
    if (claimed) {
      return false;
    }
    claimed = true;
    return true;
  }

  void publish_completion() {
    std::unique_lock<when_mutex> lock(mtx);
    // Keep winner selection separate from publication: user values may resume other branches.
    completed.store(true, std::memory_order_release);
    if (parent_handle) {
      lock.unlock();
      detail::post_resume_via(parent_exec, parent_handle);
    }
  }

#ifndef CORO_DISABLE_EXCEPTION
  void set_exception(std::exception_ptr ex) {
    if (try_claim()) {
      exception = std::move(ex);
      ex = nullptr;
      publish_completion();
    }
  }
#endif

  template <size_t Index, typename T>
  void set_result(std::optional<T>& value) {
    if (!try_claim()) {
      return;
    }
    completed_index = Index;
#ifndef CORO_DISABLE_EXCEPTION
    try {
#endif
      result.template emplace<Index + 1>(std::move(*value));
#ifndef CORO_DISABLE_EXCEPTION
    } catch (...) {
      exception = std::current_exception();
    }
#endif
    // Moving or destroying a user value must not hold the shared-state mutex.
    // End the catch and release the source before publishing completion to the parent.
    value.reset();
    publish_completion();
  }

  template <size_t Index>
  void set_completed_at() {
    if (try_claim()) {
      completed_index = Index;
      result.template emplace<Index + 1>(void_placeholder{});
      publish_completion();
    }
  }
};

// State for when_any (all void case)
template <typename... Ts>
struct when_any_state_impl<true, Ts...> {
  size_t completed_index = 0;
  when_flag completed{false};
  std::coroutine_handle<> parent_handle;
  executor* parent_exec = nullptr;
#ifdef CORO_DEBUG_ASYNC_STACK
  std::uint64_t debug_parent_id_ = 0;
#endif
  mutable when_mutex mtx;  // Mutex to protect shared state access
#ifndef CORO_DISABLE_EXCEPTION
  std::exception_ptr exception;  // Add exception support
#endif

#ifndef CORO_DISABLE_EXCEPTION
  void set_exception(std::exception_ptr ex) {
    std::unique_lock<when_mutex> lock(mtx);
    if (!completed.load(std::memory_order_relaxed)) {
      exception = std::move(ex);
      ex = nullptr;
      // Publish completion only after the result or exception is fully initialized.
      completed.store(true, std::memory_order_release);
      if (parent_handle) {
        lock.unlock();
        detail::post_resume_via(parent_exec, parent_handle);
      }
    }
  }
#endif

  template <size_t Index>
  void set_completed_at() {
    std::unique_lock<when_mutex> lock(mtx);
    if (!completed.load(std::memory_order_relaxed)) {
      completed_index = Index;
      // Publish completion only after the result or exception is fully initialized.
      completed.store(true, std::memory_order_release);
      if (parent_handle) {
        lock.unlock();
        detail::post_resume_via(parent_exec, parent_handle);
      }
    }
  }
};

template <typename... Ts>
struct when_any_state : when_any_state_impl<all_void<Ts...>::value, Ts...> {};

// Individual task wrapper for when_any
template <size_t Index, typename T, typename State>
awaitable<void> when_any_task(awaitable<T> task, shared_ptr<State> state) {
#ifndef CORO_DISABLE_EXCEPTION
  std::exception_ptr failure;
  try {
#endif
    if constexpr (std::is_void_v<T>) {
      // Consume a temporary so the child's frame is released before notifying the parent.
      co_await awaitable<T>{std::move(task)};
      state->template set_completed_at<Index>();
    } else {
      std::optional<T> result{std::in_place, co_await awaitable<T>{std::move(task)}};
      state->template set_result<Index>(result);
    }
#ifndef CORO_DISABLE_EXCEPTION
  } catch (...) {
    failure = std::current_exception();
  }
  // End the catch before publishing, so it cannot retain the exception after the parent returns.
  if (failure) {
    state->set_exception(std::exchange(failure, {}));
  }
#endif
}

// Helper to select correct when_any_result implementation
template <bool AllVoid, typename... Ts>
struct when_any_result_impl_selector;

// Specialization for all void
template <typename... Ts>
struct when_any_result_impl_selector<true, Ts...> {
  struct type {
    size_t index;
  };
};

// Specialization for at least one non-void (uses void_placeholder for void types)
template <typename... Ts>
struct when_any_result_impl_selector<false, Ts...> {
  struct type {
    size_t index;
    std::variant<std::monostate, void_to_placeholder_t<Ts>...> value;

    template <size_t I>
    auto& get() {
      return std::get<I + 1>(value);
    }

    template <size_t I>
    const auto& get() const {
      return std::get<I + 1>(value);
    }
  };
};

// Result type for when_any
template <typename... Ts>
struct when_any_result : when_any_result_impl_selector<all_void<Ts...>::value, Ts...>::type {};

// Awaiter for getting executor in when_any
template <typename State>
struct when_any_init_state_awaiter {
  State* state_;

  bool await_ready() const noexcept {
    return false;
  }

  template <typename Promise>
  bool await_suspend(std::coroutine_handle<Promise> h) {
    // State is still private: initialize before posting the launch or starting any children.
    state_->parent_exec = h.promise().executor_;
#ifdef CORO_DEBUG_ASYNC_STACK
    state_->debug_parent_id_ = h.promise().debug_node_.id_;
#endif
    if (state_->parent_exec) {
      // Queue the launch so nested combiners cannot recursively dispatch their children.
      detail::post_resume_via(state_->parent_exec, h);
      return true;
    }
    return false;
  }

  void await_resume() noexcept {}
};

// Awaiter for waiting any task to complete (with values)
template <typename State, typename ResultType, bool AllVoid>
struct when_any_awaiter_impl {
  shared_ptr<State> state_;

  bool await_ready() const noexcept {
    return state_->completed.load(std::memory_order_acquire);
  }

  bool await_suspend(std::coroutine_handle<> h) {
    std::lock_guard<when_mutex> lock(state_->mtx);
    state_->parent_handle = h;
    // Completion writes happen under state_->mtx, which already provides acquire-release synchronization.
    return !state_->completed.load(std::memory_order_relaxed);
  }

  ResultType await_resume() {
    typename State::result_cleanup cleanup{state_.get()};
#ifndef CORO_DISABLE_EXCEPTION
    if (auto error = std::exchange(state_->exception, {})) {
      std::rethrow_exception(error);
    }
#endif
    return ResultType{state_->completed_index, std::move(state_->result)};
  }
};

// Awaiter for waiting any task to complete (all void)
template <typename State, typename ResultType>
struct when_any_awaiter_impl<State, ResultType, true> {
  shared_ptr<State> state_;

  bool await_ready() const noexcept {
    return state_->completed.load(std::memory_order_acquire);
  }

  bool await_suspend(std::coroutine_handle<> h) {
    std::lock_guard<when_mutex> lock(state_->mtx);
    state_->parent_handle = h;
    // Completion writes happen under state_->mtx, which already provides acquire-release synchronization.
    return !state_->completed.load(std::memory_order_relaxed);
  }

  ResultType await_resume() {
#ifndef CORO_DISABLE_EXCEPTION
    if (auto error = std::exchange(state_->exception, {})) {
      std::rethrow_exception(error);
    }
#endif
    return ResultType{state_->completed_index};
  }
};

template <typename State, typename ResultType, typename... Ts>
struct when_any_awaiter : when_any_awaiter_impl<State, ResultType, all_void<Ts...>::value> {
  using base = when_any_awaiter_impl<State, ResultType, all_void<Ts...>::value>;
  using base::state_;

  explicit when_any_awaiter(shared_ptr<State> state) : base{std::move(state)} {}
};

// Helper for expanding parameter pack
template <typename... Awaitables, size_t... Is>
awaitable<when_any_result<awaitable_result_t<Awaitables>...>> when_any_impl(std::index_sequence<Is...>, Awaitables... awaitables) {
  using result_type = when_any_result<awaitable_result_t<Awaitables>...>;
  using state_type = when_any_state<awaitable_result_t<Awaitables>...>;
  auto state = make_shared<state_type>();

  // Init state from current coroutine context
  co_await when_any_init_state_awaiter<state_type>{state.get()};

  // Launch all tasks
#ifndef CORO_DISABLE_EXCEPTION
  std::exception_ptr launch_failure;
#endif
  auto launch_task = [&]<size_t I, typename Aw>(executor* parent_exec, Aw& aw) {
    auto* exec = aw.get_executor() ? aw.get_executor() : parent_exec;
    assert(exec && "when_any requires an executor unless every child awaitable is already bound to one");
    auto task = when_any_task<I>(std::move(aw), state);
#ifdef CORO_DEBUG_ASYNC_STACK
    task.current_coro_handle_.promise().debug_node_.set_parent(state->debug_parent_id_);
#endif
    task.bind_executor(*exec).detach(*exec);
  };
#ifndef CORO_DISABLE_EXCEPTION
  try {
#endif
    (launch_task.template operator()<Is>(state->parent_exec, awaitables), ...);
#ifndef CORO_DISABLE_EXCEPTION
  } catch (...) {
    launch_failure = std::current_exception();
  }
  if (launch_failure) {
    state->set_exception(std::exchange(launch_failure, {}));
  }
#endif

  // Wait for first to complete
  co_return co_await when_any_awaiter<state_type, result_type, awaitable_result_t<Awaitables>...>{std::move(state)};
}

}  // namespace detail

// when_any: returns as soon as any awaitable completes
template <typename... Awaitables>
  requires(detail::is_awaitable_v<std::decay_t<Awaitables>> && ...)
auto when_any(Awaitables&&... awaitables) {
  static_assert(sizeof...(Awaitables) > 0, "when_any requires at least one awaitable");
  return detail::when_any_impl<std::decay_t<Awaitables>...>(std::index_sequence_for<std::decay_t<Awaitables>...>{},
                                                            std::forward<Awaitables>(awaitables)...);
}

namespace detail {

template <typename T>
struct when_any_vector_state {
  using storage_type = std::conditional_t<std::is_void_v<T>, void_placeholder, std::optional<T>>;

  size_t winning_index = 0;
  storage_type result{};
  when_flag completed{false};
  std::coroutine_handle<> parent_handle{};
  executor* parent_exec = nullptr;
#ifdef CORO_DEBUG_ASYNC_STACK
  uint64_t debug_parent_id_ = 0;
#endif
  when_mutex mtx;
#ifndef CORO_DISABLE_EXCEPTION
  std::exception_ptr exception;
#endif

  void take_parent_locked(std::coroutine_handle<>& h, executor*& exec) noexcept {
    h = parent_handle;
    exec = parent_exec;
    parent_handle = {};
  }

  template <typename U = T>
    requires(!std::is_void_v<U>)
  void set_value(size_t index, U&& val) {
    std::coroutine_handle<> h{};
    executor* exec = nullptr;
    {
      std::lock_guard<when_mutex> lock(mtx);
      if (completed.load(std::memory_order_relaxed)) {
        return;
      }
      winning_index = index;
      result.emplace(std::forward<U>(val));
      completed.store(true, std::memory_order_release);
      take_parent_locked(h, exec);
    }
    if (h) {
      resume_via(exec, h);
    }
  }

  void set_void(size_t index) {
    std::coroutine_handle<> h{};
    executor* exec = nullptr;
    {
      std::lock_guard<when_mutex> lock(mtx);
      if (completed.load(std::memory_order_relaxed)) {
        return;
      }
      winning_index = index;
      completed.store(true, std::memory_order_release);
      take_parent_locked(h, exec);
    }
    if (h) {
      resume_via(exec, h);
    }
  }

#ifndef CORO_DISABLE_EXCEPTION
  void set_exception(std::exception_ptr ex) {
    std::coroutine_handle<> h{};
    executor* exec = nullptr;
    {
      std::lock_guard<when_mutex> lock(mtx);
      if (completed.load(std::memory_order_relaxed)) {
        return;
      }
      exception = std::move(ex);
      completed.store(true, std::memory_order_release);
      take_parent_locked(h, exec);
    }
    if (h) {
      resume_via(exec, h);
    }
  }
#endif
};

template <typename T>
awaitable<void> when_any_vector_task(size_t index, awaitable<T> task, shared_ptr<when_any_vector_state<T>> state) {
#ifndef CORO_DISABLE_EXCEPTION
  std::exception_ptr failure;
  try {
#endif
    if constexpr (std::is_void_v<T>) {
      co_await std::move(task);
      state->set_void(index);
    } else {
      auto result = co_await std::move(task);
      state->set_value(index, std::move(result));
    }
#ifndef CORO_DISABLE_EXCEPTION
  } catch (...) {
    failure = std::current_exception();
  }
  if (failure) {
    state->set_exception(std::move(failure));
  }
#endif
}

template <typename T>
struct when_any_vector_awaiter {
  using return_type = std::conditional_t<std::is_void_v<T>, size_t, std::pair<size_t, T>>;

  shared_ptr<when_any_vector_state<T>> state;

  bool await_ready() const noexcept {
    return state->completed.load(std::memory_order_acquire);
  }

  template <typename Promise>
  bool await_suspend(std::coroutine_handle<Promise> h) noexcept {
    std::lock_guard<when_mutex> lock(state->mtx);
    if (state->completed.load(std::memory_order_relaxed)) {
      return false;
    }
    state->parent_handle = h;
    return true;
  }

  return_type await_resume() {
#ifndef CORO_DISABLE_EXCEPTION
    if (state->exception) {
      auto error = std::exchange(state->exception, {});
      std::rethrow_exception(error);
    }
#endif
    if constexpr (std::is_void_v<T>) {
      return state->winning_index;
    } else {
      return {state->winning_index, std::move(*state->result)};
    }
  }
};

template <typename T>
awaitable<std::conditional_t<std::is_void_v<T>, size_t, std::pair<size_t, T>>> when_any_vector_impl(std::vector<awaitable<T>> awaitables) {
  assert(!awaitables.empty() && "when_any requires at least one awaitable");
  auto state = make_shared<when_any_vector_state<T>>();
  co_await when_any_init_state_awaiter<when_any_vector_state<T>>{state.get()};

#ifndef CORO_DISABLE_EXCEPTION
  std::exception_ptr launch_failure;
  try {
#endif
    for (size_t i = 0; i < awaitables.size(); ++i) {
      auto& aw = awaitables[i];
      auto* exec = aw.get_executor() ? aw.get_executor() : state->parent_exec;
      assert(exec && "when_any requires an executor unless every child awaitable is already bound to one");
      auto task = when_any_vector_task<T>(i, std::move(aw), state);
#ifdef CORO_DEBUG_ASYNC_STACK
      task.current_coro_handle_.promise().debug_node_.set_parent(state->debug_parent_id_);
#endif
      task.bind_executor(*exec).detach(*exec);
    }
#ifndef CORO_DISABLE_EXCEPTION
  } catch (...) {
    launch_failure = std::current_exception();
  }
  if (launch_failure) {
    state->set_exception(std::exchange(launch_failure, {}));
  }
#endif

  co_return co_await when_any_vector_awaiter<T>{std::move(state)};
}

}  // namespace detail

// when_any: returns {winning_index, result} (or winning_index for void) as soon as any awaitable completes.
template <typename T>
auto when_any(std::vector<awaitable<T>> awaitables) {
  return detail::when_any_vector_impl<T>(std::move(awaitables));
}

}  // namespace coro
