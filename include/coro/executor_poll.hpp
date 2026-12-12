#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <utility>

#include "executor_base.hpp"

namespace coro {

class executor_poll : public executor_base {
 private:
  template <typename>
  friend struct awaitable;

  // Use distinct sentinels for an unbound executor and a thread that has never driven one.
  static constexpr auto no_driver = (std::numeric_limits<std::uintptr_t>::max)();
  inline static constinit thread_local std::uintptr_t driver_token_ = no_driver;

  // TLS addresses and thread ids can be reused after a driver exits.
  static std::uintptr_t allocate_driver_token() noexcept {
    static std::atomic<std::uintptr_t> next{1};
    auto token = next.load(std::memory_order_relaxed);
    do {
      if (token == no_driver) {
        std::terminate();  // Exhausted the token space. Never reuse a previous driver's identity.
      }
    } while (!next.compare_exchange_weak(token, token + 1, std::memory_order_relaxed));
    return token;
  }

 protected:
  std::atomic<std::uintptr_t> running_thread_token_{0};

  static std::uintptr_t current_thread_token() noexcept {
    if (driver_token_ == no_driver) {
      driver_token_ = allocate_driver_token();
    }
    return driver_token_;
  }

  bool on_driver_thread() const noexcept {
    return running_thread_token_.load(std::memory_order_acquire) == driver_token_;
  }

  void ensure_running_thread_token() noexcept {
    // Only this fixed polling thread initializes the token; the check needs no acquire ordering.
    if (!running_thread_token_.load(std::memory_order_relaxed)) {
      running_thread_token_.store(current_thread_token(), std::memory_order_release);
    }
  }

 public:
  executor_poll() = default;
  ~executor_poll() override = default;

  executor_poll(const executor_poll&) = delete;
  executor_poll(executor_poll&&) = delete;
  executor_poll& operator=(const executor_poll&) = delete;
  executor_poll& operator=(executor_poll&&) = delete;

  // Call only from one fixed thread. Each call executes at most one ready task; after stop(), none.
  // Return the number of ready tasks invoked (0 or 1), skipping empty callbacks without waiting.
  std::size_t poll_one() {
    ensure_running_thread_token();

    while (auto task = get_next_task()) {
      if (task.callable()) {
        task();
        return 1;
      }
    }
    return 0;
  }

  // After the first poll_one(), dispatch inline on that fixed thread, including between polls and after stop().
  // Other callers use post(), which rejects submissions after stop().
  void dispatch(std::function<void()> fn) override {
    if (!fn) {
      return;
    }
    if (on_driver_thread()) {
      fn();
    } else {
      post(std::move(fn));
    }
  }
};

}  // namespace coro
