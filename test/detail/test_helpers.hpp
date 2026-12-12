#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <thread>
#include <utility>

#include "assert_def.h"
#include "coro/coro.hpp"
#include "coro/executor_loop.hpp"
#include "coro/executor_poll.hpp"
#include "coro/time.hpp"

namespace test_helpers {

template <typename PRED>
inline bool wait_until_sync(PRED&& pred, std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!pred()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

template <typename PRED>
inline coro::async<void> wait_until(PRED pred, std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!pred()) {
    ASSERT(std::chrono::steady_clock::now() < deadline);
    co_await coro::sleep(std::chrono::milliseconds(1));
  }
  co_return;
}

struct depth_tracking_executor : coro::executor_poll {
  std::size_t depth = 0;
  std::size_t max_depth = 0;

  void dispatch(std::function<void()> fn) override {
    ++depth;
    max_depth = std::max(max_depth, depth);
    struct scope_exit {
      std::size_t& depth;
      ~scope_exit() {
        --depth;
      }
    } exit{depth};
    executor_poll::dispatch(std::move(fn));
  }
};

struct executor_thread {
  coro::executor_loop exec;
  std::thread::id tid{};
  std::thread worker;

  executor_thread() {
    std::atomic<bool> ready{false};
    worker = std::thread([this, &ready] {
      tid = std::this_thread::get_id();
      ready.store(true, std::memory_order_release);
      exec.run_loop();
    });
    ASSERT(wait_until_sync([&] {
      return ready.load(std::memory_order_acquire);
    }));
  }

  executor_thread(const executor_thread&) = delete;
  executor_thread& operator=(const executor_thread&) = delete;

  void stop() {
    exec.stop();
  }

  void join() {
    if (worker.joinable()) {
      worker.join();
    }
  }

  ~executor_thread() {
    exec.stop();
    join();
  }
};

}  // namespace test_helpers
