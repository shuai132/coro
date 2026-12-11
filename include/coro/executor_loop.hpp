#pragma once

#include <condition_variable>
#include <mutex>

#include "executor_poll.hpp"

namespace coro {
class executor_loop : public executor_poll {
 private:
  std::condition_variable condition_;
  bool waiting_ = false;  // Protected by queue_mutex_, including the transition into wait().

 protected:
  void notify_waiters(bool stopping) override {
    if (!waiting_) {
      return;
    }
    if (stopping) {
      condition_.notify_all();
    } else {
      condition_.notify_one();
    }
  }

 public:
  executor_loop() = default;
  ~executor_loop() override {
    executor_loop::stop();
  }

  executor_loop(const executor_loop&) = delete;
  executor_loop(executor_loop&&) = delete;
  executor_loop& operator=(const executor_loop&) = delete;
  executor_loop& operator=(executor_loop&&) = delete;

  // Like poll_one(), call only from one fixed thread. stop() wakes the loop without draining queued work.
  void run_loop() {
    ensure_running_thread_token();
    for (;;) {
      queued_task task;
      {
        std::unique_lock<std::mutex> lock(queue_mutex_);
        for (;;) {
          if (stop_.load(std::memory_order_acquire)) {
            return;
          }
          task = get_next_task_locked();
          if (task) {
            break;
          }
          struct wait_guard {
            bool& waiting;
            ~wait_guard() {
              waiting = false;
            }
          };
          waiting_ = true;
          wait_guard guard{waiting_};
          if (delayed_task_queue_.empty() || delayed_task_queue_.top().execute_at == std::chrono::steady_clock::time_point::max()) {
            condition_.wait(lock);
          } else {
            auto next_wakeup = delayed_task_queue_.top().execute_at;
            condition_.wait_until(lock, next_wakeup);
          }
        }
      }
      if (task.callable()) {
        task();
      }
    }
  }
};
}  // namespace coro
