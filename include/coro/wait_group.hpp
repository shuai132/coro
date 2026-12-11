#pragma once

#include <atomic>
#include <cassert>
#include <climits>
#include <coroutine>
#include <mutex>
#include <utility>

#include "coro/coro.hpp"
#include "coro/detail/resume.hpp"
#include "coro/detail/thread_support.hpp"
#include "coro/detail/waiter_registration.hpp"
#include "coro/dummy_mutex.hpp"

namespace coro {

// Coroutine-safe wait group, similar to Go's sync.WaitGroup
// Allows coordination between multiple coroutines
//
// Template parameter MUTEX controls internal thread safety:
//   - std::mutex: Thread-safe for multithreaded use (default)
//   - dummy_mutex: No lock overhead for single-threaded use
#if CORO_DETAIL_HAS_STD_MUTEX
template <typename MUTEX = std::mutex>
#else
template <typename MUTEX>
#endif
struct wait_group_t {
 private:
  // Intrusive list node for waiting coroutines
  struct waiter_node {
    std::coroutine_handle<> handle;
    executor* exec{};
    waiter_node* next{};
    detail::waiter_registration<MUTEX> registration_;
  };

 public:
  wait_group_t() : counter_(0), head_(nullptr), tail_(nullptr) {}

  ~wait_group_t() {
    assert(counter_ == 0);
    assert(head_ == nullptr);
    assert(tail_ == nullptr);
  }

  wait_group_t(const wait_group_t&) = delete;
  wait_group_t(wait_group_t&&) = delete;
  wait_group_t& operator=(const wait_group_t&) = delete;
  wait_group_t& operator=(wait_group_t&&) = delete;

  // Add delta to the wait group counter
  // Similar to Go's wg.Add(delta)
  void add(int delta) {
    waiter_node* nodes_to_resume = nullptr;

    {
      std::lock_guard<MUTEX> lock(mutex_);
      const auto new_counter = static_cast<long long>(counter_) + delta;
      assert(new_counter >= 0);
      assert(new_counter <= INT_MAX);
      counter_ = static_cast<int>(new_counter);

      // Check if counter reached zero and collect waiters
      if (counter_ == 0) {
        nodes_to_resume = head_;
        head_ = nullptr;
        tail_ = nullptr;
      }
    }

    // Resume all waiting coroutines outside the lock
    if (nodes_to_resume) {
      waiter_node* node = nodes_to_resume;
      while (node) {
        auto next_handle = node->handle;
        auto* next_exec = node->exec;
        waiter_node* next_node = node->next;

        if (node->registration_.notify()) {
          detail::post_resume_via(next_exec, next_handle);
        }

        node = next_node;
      }
    }
  }

  // Decrement the wait group counter by 1
  // Similar to Go's wg.Done()
  void done() {
    add(-1);
  }

  // Wait until the wait group counter becomes zero
  // Similar to Go's wg.Wait()
  struct wait_awaitable {
    wait_group_t* wg_;
    waiter_node node_{};

    bool await_ready() noexcept(noexcept(std::declval<MUTEX&>().lock())) {
      // Check if counter is already zero
      std::lock_guard<MUTEX> lock(wg_->mutex_);
      return wg_->counter_ == 0;
    }

    template <typename Promise>
    bool await_suspend(std::coroutine_handle<Promise> h) {
      // Initialize the node
      node_.handle = h;
      node_.exec = h.promise().executor_;
      node_.next = nullptr;
      node_.registration_.reset();

      {
        std::lock_guard<MUTEX> lock(wg_->mutex_);

        // Double check counter after acquiring lock
        if (wg_->counter_ == 0) {
          return false;  // Don't suspend
        }

        // Add to waiting list
        waiter_node* old_tail = wg_->tail_;
        if (old_tail) {
          old_tail->next = &node_;
        } else {
          wg_->head_ = &node_;
        }
        wg_->tail_ = &node_;
      }

      // Suspend
      return node_.registration_.suspend();
    }

    void await_resume() noexcept {
      // Counter has reached zero
    }
  };

  // Wait for the counter to reach zero
  // Usage: co_await wg.wait();
  auto wait() const noexcept {
    return wait_awaitable{const_cast<wait_group_t*>(this)};
  }

  // Support direct co_await on wait_group object
  // Usage: co_await wg;
  auto operator co_await() const noexcept {
    return wait_awaitable{const_cast<wait_group_t*>(this)};
  }

  // Get current counter value (for debugging/testing)
  int get_count() const noexcept(noexcept(std::declval<MUTEX&>().lock())) {
    std::lock_guard<MUTEX> lock(mutex_);
    return counter_;
  }

 private:
  int counter_;          // Current counter value
  mutable MUTEX mutex_;  // Internal mutex to protect counter and queue
  waiter_node* head_;    // Head of waiting list
  waiter_node* tail_;    // Tail of waiting list
};

// Type aliases for convenience
#if CORO_DETAIL_HAS_STD_MUTEX
using wait_group = wait_group_t<std::mutex>;
using wait_group_mt = wait_group_t<std::mutex>;
#endif
using wait_group_st = wait_group_t<dummy_mutex>;

}  // namespace coro
