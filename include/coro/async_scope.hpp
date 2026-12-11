#pragma once

#include <cassert>
#include <coroutine>
#include <exception>
#include <mutex>
#include <type_traits>
#include <utility>

#include "coro/coro.hpp"
#include "coro/detail/thread_support.hpp"
#include "coro/dummy_mutex.hpp"
#include "coro/wait_group.hpp"

namespace coro {

// Structured concurrency scope that tracks all spawned tasks and awaits their completion on join().
// All spawned tasks must be joined before the scope is destroyed.
//
// Template parameter MUTEX controls internal thread safety:
//   - std::mutex: Thread-safe for multithreaded use (default)
//   - dummy_mutex: No lock overhead for single-threaded use
#if CORO_DETAIL_HAS_STD_MUTEX
template <typename MUTEX = std::mutex>
#else
template <typename MUTEX>
#endif
struct async_scope_t {
 private:
  struct done_guard {
    wait_group_t<MUTEX>* wg_ = nullptr;

    explicit done_guard(wait_group_t<MUTEX>* wg) noexcept : wg_(wg) {}
    ~done_guard() {
      if (wg_) {
        wg_->done();
      }
    }

    done_guard(const done_guard&) = delete;
    done_guard& operator=(const done_guard&) = delete;
    done_guard(done_guard&& other) noexcept : wg_(std::exchange(other.wg_, nullptr)) {}
    done_guard& operator=(done_guard&&) = delete;
  };

  template <typename T>
  static async<void> run_scoped(async_scope_t* scope, done_guard guard, awaitable<T> task) {
    (void)scope;
    (void)guard;
#ifndef CORO_DISABLE_EXCEPTION
    try {
#endif
      if constexpr (std::is_void_v<T>) {
        co_await std::move(task);
      } else {
        (void)co_await std::move(task);
      }
#ifndef CORO_DISABLE_EXCEPTION
    } catch (...) {
      scope->capture_exception(std::current_exception());
    }
#endif
  }

#ifndef CORO_DISABLE_EXCEPTION
  void capture_exception(std::exception_ptr ex) noexcept {
    std::lock_guard<MUTEX> lock(exception_mutex_);
    if (!first_exception_) {
      first_exception_ = std::move(ex);
    }
  }

  std::exception_ptr take_exception() noexcept {
    std::lock_guard<MUTEX> lock(exception_mutex_);
    return std::exchange(first_exception_, nullptr);
  }
#endif

 public:
  async_scope_t() = default;

  ~async_scope_t() {
    assert(wg_.get_count() == 0 && "async_scope destroyed with pending tasks; call co_await scope.join() first");
  }

  async_scope_t(const async_scope_t&) = delete;
  async_scope_t(async_scope_t&&) = delete;
  async_scope_t& operator=(const async_scope_t&) = delete;
  async_scope_t& operator=(async_scope_t&&) = delete;

  // Spawn a task tracked by this scope on the given executor.
  template <typename T>
  void spawn(executor& exec, awaitable<T> task) {
    wg_.add(1);
    done_guard guard{&wg_};
    auto wrapped = run_scoped(this, std::move(guard), std::move(task));
    wrapped.detach(exec);
  }

  template <typename T>
  struct spawn_local_awaiter {
    async_scope_t* scope_;
    awaitable<T> task_;

    [[nodiscard]] bool await_ready() const noexcept {
      return false;
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> h) {
      auto* exec = h.promise().executor_;
      assert(exec && "async_scope::spawn_local requires an active executor");
      scope_->spawn(*exec, std::move(task_));
      return false;
    }

    void await_resume() const noexcept {}
  };

  // Spawn a task tracked by this scope on the current coroutine's executor.
  template <typename T>
  [[nodiscard]] auto spawn_local(awaitable<T> task) noexcept {
    return spawn_local_awaiter<T>{this, std::move(task)};
  }

#ifndef CORO_DISABLE_EXCEPTION
  struct join_awaitable {
    async_scope_t* scope_;
    typename wait_group_t<MUTEX>::wait_awaitable wait_;

    bool await_ready() const noexcept {
      return wait_.await_ready();
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> h) {
      return wait_.await_suspend(h);
    }

    void await_resume() {
      wait_.await_resume();
      if (auto ex = scope_->take_exception()) {
        std::rethrow_exception(ex);
      }
    }
  };

  // Wait until all tasks spawned in this scope have completed.
  // Rethrows the first exception thrown by any spawned task, if any.
  [[nodiscard]] auto join() noexcept {
    return join_awaitable{this, wg_.wait()};
  }
#else
  // Wait until all tasks spawned in this scope have completed.
  [[nodiscard]] auto join() noexcept {
    return wg_.wait();
  }
#endif

  // Return the number of currently pending tasks in this scope.
  [[nodiscard]] int pending() const noexcept {
    return wg_.get_count();
  }

 private:
  wait_group_t<MUTEX> wg_;
#ifndef CORO_DISABLE_EXCEPTION
  MUTEX exception_mutex_;
  std::exception_ptr first_exception_{};
#endif
};

#if CORO_DETAIL_HAS_STD_MUTEX
using async_scope = async_scope_t<std::mutex>;
using async_scope_mt = async_scope_t<std::mutex>;
#endif
using async_scope_st = async_scope_t<dummy_mutex>;

}  // namespace coro
