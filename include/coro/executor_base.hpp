#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <queue>
#include <utility>
#include <vector>

#include "coro/detail/deadline.hpp"
#include "executor.hpp"

namespace coro {
// Shared queues for built-in executors; derived types provide dispatch() and task driving.
class executor_base : public coro::executor {
 protected:
  executor_base() = default;

  struct DelayedTask {
    std::chrono::steady_clock::time_point execute_at;
    task_fn task;
  };

  struct DelayedTaskCompare {
    bool operator()(const DelayedTask& lhs, const DelayedTask& rhs) const noexcept {
      return lhs.execute_at > rhs.execute_at;
    }
  };

 protected:
  std::mutex queue_mutex_;
  std::queue<task_fn> task_queue_;
  std::priority_queue<DelayedTask, std::vector<DelayedTask>, DelayedTaskCompare> delayed_task_queue_;
  std::atomic<bool> stop_{false};
  bool prefer_delayed_{true};  // Protected by queue_mutex_.

 protected:
  // Notify before releasing queue_mutex_, so consuming the task also observes notification completion.
  virtual void notify_waiters([[maybe_unused]] bool stopping) {}

  task_fn get_next_task() {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (stop_.load(std::memory_order_acquire)) {
      return {};
    }
    return get_next_task_locked();
  }

  // Alternate ready queues so neither can starve the other by replenishing itself.
  task_fn get_next_task_locked() {
    if (!delayed_task_queue_.empty() && (prefer_delayed_ || task_queue_.empty()) &&
        delayed_task_queue_.top().execute_at <= std::chrono::steady_clock::now()) {
      auto task = std::move(const_cast<DelayedTask&>(delayed_task_queue_.top()).task);
      delayed_task_queue_.pop();
      prefer_delayed_ = false;
      return task;
    } else if (!task_queue_.empty()) {
      auto task = std::move(task_queue_.front());
      task_queue_.pop();
      prefer_delayed_ = true;
      return task;
    }
    return {};
  }

  bool has_pending_tasks() {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (!delayed_task_queue_.empty() && delayed_task_queue_.top().execute_at <= std::chrono::steady_clock::now()) {
      return true;
    }
    return !task_queue_.empty();
  }

 public:
  ~executor_base() override {
    executor_base::stop();
  }

  executor_base(const executor_base&) = delete;
  executor_base(executor_base&&) = delete;
  executor_base& operator=(const executor_base&) = delete;
  executor_base& operator=(executor_base&&) = delete;

  // Submissions after stop(), including coroutine resumptions, are discarded on every thread.
  // Rejected callbacks are released without invocation.
  void post(task_fn fn) override {
    if (!fn || stop_.load(std::memory_order_acquire)) {
      return;
    }
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (stop_.load(std::memory_order_acquire)) {
      return;
    }
    task_queue_.emplace(std::move(fn));
    notify_waiters(false);
  }

  // Like post(), reject new timers after stop(); accepted timers keep their original deadlines.
  void post_delayed_ns(task_fn fn, const uint64_t delay_ns) override {
    if (!fn || stop_.load(std::memory_order_acquire)) {
      return;
    }
    // Keep DelayedTask outside the lock scope so any failed push destroys user captures unlocked.
    DelayedTask task{{}, std::move(fn)};
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (stop_.load(std::memory_order_acquire)) {
      return;
    }
    task.execute_at = detail::delayed_deadline(delay_ns);
    const bool notify = delayed_task_queue_.empty() || task.execute_at < delayed_task_queue_.top().execute_at;
    delayed_task_queue_.push(std::move(task));
    if (notify) {
      notify_waiters(false);
    }
  }

  // Reject new posts and timers, stop dequeuing, then notify runners.
  // Queued tasks remain owned until destruction. This neither cancels coroutines nor joins runner threads,
  // and derived dispatch() implementations may still invoke callbacks inline.
  virtual void stop() {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    stop_.store(true, std::memory_order_release);
    notify_waiters(true);
  }

  bool stopped() const noexcept {
    return stop_.load(std::memory_order_acquire);
  }
};

}  // namespace coro
