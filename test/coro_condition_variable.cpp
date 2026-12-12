/// config debug
#define CORO_DEBUG_PROMISE_LEAK
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "assert_def.h"
#include "coro.hpp"
#include "log.h"
#include "registration_lifetime.hpp"
#include "test_helpers.hpp"
#include "utils.hpp"

using namespace coro;

static_assert(noexcept(std::declval<condition_variable&>().wait(std::declval<coro::mutex&>()).await_resume()));

#ifndef CORO_DISABLE_EXCEPTION
struct failing_unlock_mutex {
  std::function<void()> before_failure_;
  bool fail_ = true;

  void unlock() {
    if (std::exchange(fail_, false)) {
      if (before_failure_) {
        before_failure_();
      }
      throw std::runtime_error("user unlock failed");
    }
  }
};

template <typename CV>
async<void> await_unlock_failure(CV& cv, failing_unlock_mutex& mutex, bool& caught) {
  try {
    co_await cv.wait(mutex);
  } catch (const std::runtime_error&) {
    caught = true;
  }
}

template <typename CV>
async<void> await_after_unlock_failure(CV& cv, bool& completed) {
  dummy_mutex mutex;
  co_await cv.wait(mutex);
  completed = true;
}

template <typename CV>
void test_unlock_failure_cleanup() {
  for (bool notify_during_unlock : {false, true}) {
    CV cv;
    failing_unlock_mutex mutex;
    if (notify_during_unlock) {
      mutex.before_failure_ = [&] {
        cv.notify_all();
      };
    }
    bool caught = false;
    {
      auto failed = await_unlock_failure(cv, mutex, caught);
      failed.current_coro_handle_.resume();
      ASSERT(failed.current_coro_handle_.done());
      failed.await_resume();
    }
    ASSERT(caught);
    // Exercise notification after the failed frame has been destroyed.
    cv.notify_one();
    cv.notify_all();
    bool completed = false;
    {
      auto next = await_after_unlock_failure(cv, completed);
      next.current_coro_handle_.resume();
      ASSERT(!completed);
      cv.notify_one();
      ASSERT(completed);
      next.await_resume();
    }
    check_coro_leak();
  }
}

struct unlock_failure_handoff_state {
  std::atomic<bool> notifier_dequeued_{false};
  std::atomic<bool> release_notifier_{false};
  std::atomic<bool> armed_{false};
};

static unlock_failure_handoff_state* current_unlock_failure_handoff_state;

struct paused_notification_mutex {
  std::mutex mutex_;
  unlock_failure_handoff_state* state_ = current_unlock_failure_handoff_state;

  void lock() {
    mutex_.lock();
  }
  void unlock() noexcept {
    mutex_.unlock();
    if (state_->armed_.exchange(false, std::memory_order_acq_rel)) {
      state_->notifier_dequeued_.store(true, std::memory_order_release);
      ASSERT(test_helpers::wait_until_sync([this] {
        return state_->release_notifier_.load(std::memory_order_acquire);
      }));
    }
  }
};

void test_unlock_failure_during_notification_handoff() {
  unlock_failure_handoff_state state;
  current_unlock_failure_handoff_state = &state;
  condition_variable_t<paused_notification_mutex> cv;
  std::thread notifier;
  failing_unlock_mutex mutex;
  mutex.before_failure_ = [&] {
    state.armed_.store(true, std::memory_order_release);
    notifier = std::thread([&] {
      cv.notify_one();
    });
    ASSERT(test_helpers::wait_until_sync([&] {
      return state.notifier_dequeued_.load(std::memory_order_acquire);
    }));
  };
  bool caught = false;
  {
    auto task = await_unlock_failure(cv, mutex, caught);
    task.current_coro_handle_.resume();
    // The notifier owns the node, so the frame must stay alive until it finishes.
    ASSERT(!task.current_coro_handle_.done());
    ASSERT(!caught);
    state.release_notifier_.store(true, std::memory_order_release);
    notifier.join();
    ASSERT(task.current_coro_handle_.done());
    ASSERT(caught);
    task.await_resume();
  }
  current_unlock_failure_handoff_state = nullptr;
  check_coro_leak();
}

template <typename CV>
void test_unlock_failure_preserves_other_waiters() {
  for (int failed_index : {0, 1, 2}) {
    CV cv;
    bool completed[2]{};
    auto first = await_after_unlock_failure(cv, completed[0]);
    auto second = await_after_unlock_failure(cv, completed[1]);
    auto enqueue = [&] {
      if (!completed[0] && !first.current_coro_handle_.promise().started_) {
        first.current_coro_handle_.resume();
      } else {
        second.current_coro_handle_.resume();
      }
    };
    failing_unlock_mutex mutex;
    for (int i = 0; i < failed_index; ++i) {
      enqueue();
    }
    mutex.before_failure_ = [&] {
      for (int i = failed_index; i < 2; ++i) {
        enqueue();
      }
    };
    bool caught = false;
    {
      auto failed = await_unlock_failure(cv, mutex, caught);
      failed.current_coro_handle_.resume();
      ASSERT(failed.current_coro_handle_.done());
      ASSERT(caught);
      failed.await_resume();
    }
    cv.notify_one();
    ASSERT(completed[0]);
    ASSERT(!completed[1]);
    cv.notify_all();
    ASSERT(completed[1]);
    first.await_resume();
    second.await_resume();
  }
  check_coro_leak();
}
#endif

struct notify_on_unlock_mutex {
  coro::condition_variable* cv{};
  bool unlocked{};

  void unlock() {
    unlocked = true;
    cv->notify_one();
  }
};

async<void> cv_registration_lifetime(registration_lifetime_state& state, bool notify_all, int trigger_unlock) {
  condition_variable_t<registration_lifetime_mutex> cv;
  dummy_mutex user_mutex;
  state.trigger_unlock = trigger_unlock;
  state.release = [&cv, notify_all] {
    if (notify_all) {
      cv.notify_all();
    } else {
      cv.notify_one();
    }
  };
  state.armed = true;
  user_mutex.lock();
  co_await cv.wait(user_mutex);
  state.completed = true;
}

void test_notification_from_internal_unlock() {
  for (bool notify_all : {false, true}) {
    for (int trigger_unlock : {1, 2}) {
      check_registration_lifetime([notify_all, trigger_unlock](registration_lifetime_state& state) {
        return cv_registration_lifetime(state, notify_all, trigger_unlock);
      });
    }
  }
}

template <typename CV>
async<void> cv_reused_waiter_test() {
  CV cv;
  coro::mutex mutex;
  auto waiter = cv.wait(mutex);
  auto copied = waiter;
  auto moved = std::move(copied);
  moved = waiter;
  auto* executor = co_await current_executor();
  for (int iteration = 0; iteration < 32; ++iteration) {
    co_await mutex.lock();
    executor->post([&cv, iteration] {
      if (iteration % 2) {
        cv.notify_all();
      } else {
        cv.notify_one();
      }
    });
    co_await moved;
    ASSERT(!mutex.is_locked());
  }
}

// Test basic notify_one functionality
async<void> cv_basic_test() {
  coro::mutex mtx;
  coro::condition_variable cv;
  bool ready = false;
  event_st waiter_entered;

  auto waiter = [](coro::mutex& m, coro::condition_variable& c, bool& r, event_st& entered) -> async<void> {
    co_await m.lock();
    entered.set();
    while (!r) {
      co_await c.wait(m);
      co_await m.lock();
    }
    m.unlock();
  };

  auto notifier = [](coro::mutex& m, coro::condition_variable& c, bool& r, event_st& entered) -> async<void> {
    co_await entered;
    co_await m.lock();
    r = true;
    m.unlock();
    c.notify_one();
  };

  co_await when_all(waiter(mtx, cv, ready, waiter_entered), notifier(mtx, cv, ready, waiter_entered));
  ASSERT(ready);
  LOG("Basic test passed: OK");
}

// Test notify racing with wait's unlock path
async<void> cv_notify_during_unlock_test() {
  coro::condition_variable cv;
  notify_on_unlock_mutex mtx{&cv};
  bool resumed = false;

  co_await cv.wait(mtx);
  resumed = true;

  ASSERT(mtx.unlocked);
  ASSERT(resumed);
  LOG("Notify during unlock test passed: OK");
}

// Test notify_all functionality
async<void> cv_notify_all_test() {
  coro::mutex mtx;
  coro::condition_variable cv;
  int ready_count = 0;
  int waiter_count = 0;
  event_st all_waiting;

  auto waiter = [](coro::mutex& m, coro::condition_variable& c, int& ready, int& waiting, event_st& all_ready) -> async<void> {
    co_await m.lock();
    if (++waiting == 3) {
      all_ready.set();
    }
    co_await c.wait(m);
    co_await m.lock();
    ready++;
    m.unlock();
  };

  auto notifier = [](coro::mutex& m, coro::condition_variable& c, event_st& all_ready) -> async<void> {
    co_await all_ready;
    // Acquiring the lock guarantees all 3 waiters have entered cv.wait() and released m.
    co_await m.lock();
    m.unlock();
    c.notify_all();
  };

  co_await when_all(waiter(mtx, cv, ready_count, waiter_count, all_waiting), waiter(mtx, cv, ready_count, waiter_count, all_waiting),
                    waiter(mtx, cv, ready_count, waiter_count, all_waiting), notifier(mtx, cv, all_waiting));
  ASSERT(ready_count == 3);
  LOG("Notify all test passed: OK");
}

// Test producer-consumer pattern (no shared-flag race or detached UAF)
async<void> cv_producer_consumer_test() {
  coro::mutex mtx;
  coro::condition_variable cv;
  std::vector<int> queue;
  constexpr size_t max_size = 2;
  int remaining_producers = 2;

  auto producer = [](coro::mutex& m, coro::condition_variable& c, std::vector<int>& q, int& active, int id) -> async<void> {
    for (int i = 0; i < 3; i++) {
      co_await m.lock();
      while (q.size() >= max_size) {
        co_await c.wait(m);
        co_await m.lock();
      }
      q.push_back(id * 10 + i);
      m.unlock();
      c.notify_all();
      co_await sleep(0ms);
    }

    co_await m.lock();
    --active;
    m.unlock();
    c.notify_all();
  };

  auto consumer = [](coro::mutex& m, coro::condition_variable& c, std::vector<int>& q, int& active) -> async<int> {
    int consumed = 0;
    while (true) {
      co_await m.lock();
      while (q.empty() && active > 0) {
        co_await c.wait(m);
        co_await m.lock();
      }

      if (!q.empty()) {
        q.erase(q.begin());
        consumed++;
        m.unlock();
        c.notify_all();
        co_await sleep(0ms);
      } else {
        m.unlock();
        break;
      }
    }
    co_return consumed;
  };

  auto [total1, total2] = co_await when_all(producer(mtx, cv, queue, remaining_producers, 1), producer(mtx, cv, queue, remaining_producers, 2),
                                            consumer(mtx, cv, queue, remaining_producers), consumer(mtx, cv, queue, remaining_producers));

  ASSERT(remaining_producers == 0);
  ASSERT(total1 + total2 == 6);
  ASSERT(queue.empty());
  LOG("Producer-consumer test passed: OK (consumed: %d + %d = %d)", total1, total2, total1 + total2);
}

// Test multiple waiters woken one by one with notify_one
async<void> cv_multiple_waiters_test() {
  coro::mutex mtx;
  coro::condition_variable cv;
  int waiting_count = 0;
  int wakeup_count = 0;
  event_st all_waiting;

  auto waiter = [](coro::mutex& m, coro::condition_variable& c, int& waiting, int& woken, event_st& all_ready) -> async<void> {
    co_await m.lock();
    if (++waiting == 3) {
      all_ready.set();
    }
    co_await c.wait(m);
    co_await m.lock();
    woken++;
    m.unlock();
  };

  auto notifier = [](coro::mutex& m, coro::condition_variable& c, int& woken, event_st& all_ready) -> async<void> {
    co_await all_ready;
    co_await m.lock();
    m.unlock();
    for (int i = 0; i < 3; i++) {
      c.notify_one();
      co_await test_helpers::wait_until([&] {
        return woken == i + 1;
      });
    }
  };

  co_await when_all(waiter(mtx, cv, waiting_count, wakeup_count, all_waiting), waiter(mtx, cv, waiting_count, wakeup_count, all_waiting),
                    waiter(mtx, cv, waiting_count, wakeup_count, all_waiting), notifier(mtx, cv, wakeup_count, all_waiting));
  ASSERT(wakeup_count == 3);
  LOG("Multiple waiters test passed: OK");
}

// Test spurious wakeup handling (wait in loop with condition check)
async<void> cv_spurious_wakeup_test() {
  coro::mutex mtx;
  coro::condition_variable cv;
  int counter = 0;
  bool ready = false;
  event_st waiter_entered_1;
  event_st waiter_entered_2;

  auto waiter = [](coro::mutex& m, coro::condition_variable& c, bool& r, int& cnt, event_st& e1, event_st& e2) -> async<void> {
    co_await m.lock();
    while (!r) {
      ++cnt;
      if (cnt == 1) {
        e1.set();
      } else if (cnt == 2) {
        e2.set();
      }
      co_await c.wait(m);
      co_await m.lock();
    }
    m.unlock();
  };

  auto notifier = [](coro::mutex& m, coro::condition_variable& c, bool& r, event_st& e1, event_st& e2) -> async<void> {
    co_await e1;
    // Lock/unlock ensures waiter has released m inside cv.wait().
    co_await m.lock();
    m.unlock();
    c.notify_one();

    // Wait until the waiter re-enters the loop for the second wait.
    co_await e2;
    co_await m.lock();
    r = true;
    m.unlock();
    c.notify_one();
  };

  co_await when_all(waiter(mtx, cv, ready, counter, waiter_entered_1, waiter_entered_2),
                    notifier(mtx, cv, ready, waiter_entered_1, waiter_entered_2));
  ASSERT(ready);
  ASSERT(counter == 2);
  LOG("Spurious wakeup test passed: OK (counter=%d)", counter);
}

// Test wait with predicate (simplified syntax)
async<void> cv_wait_with_predicate_test() {
  coro::mutex mtx;
  coro::condition_variable cv;
  bool ready = false;
  int predicate_checks = 0;
  event_st checked_once;
  event_st checked_twice;

  auto waiter = [](coro::mutex& m, coro::condition_variable& c, bool& r, int& checks, event_st& e1, event_st& e2) -> async<void> {
    co_await m.lock();
    co_await c.wait(m, [&] {
      ++checks;
      if (checks == 1) {
        e1.set();
      } else if (checks == 2) {
        e2.set();
      }
      return r;
    });
    ASSERT(r);
    ASSERT(m.is_locked());
    m.unlock();
  };

  auto notifier = [](coro::mutex& m, coro::condition_variable& c, bool& r, event_st& e1, event_st& e2) -> async<void> {
    co_await e1;
    co_await m.lock();
    m.unlock();
    c.notify_one();

    co_await e2;
    co_await m.lock();
    r = true;
    m.unlock();
    c.notify_one();
  };

  co_await when_all(waiter(mtx, cv, ready, predicate_checks, checked_once, checked_twice), notifier(mtx, cv, ready, checked_once, checked_twice));
  ASSERT(ready);
  ASSERT(predicate_checks == 3);
  LOG("Wait with predicate test passed: OK");
}

// Test wait with predicate - complex condition
async<void> cv_wait_predicate_complex_test() {
  coro::mutex mtx;
  coro::condition_variable cv;
  int counter = 0;
  constexpr int target = 5;

  auto incrementer = [](coro::mutex& m, coro::condition_variable& c, int& cnt) -> async<void> {
    for (int i = 0; i < 2; i++) {
      co_await sleep(0ms);
      co_await m.lock();
      cnt++;
      m.unlock();
      c.notify_all();
    }
  };

  auto waiter = [](coro::mutex& m, coro::condition_variable& c, int& cnt) -> async<void> {
    co_await m.lock();
    co_await c.wait(m, [&] {
      return cnt >= target;
    });
    ASSERT(cnt >= target);
    m.unlock();
  };

  co_await when_all(incrementer(mtx, cv, counter), incrementer(mtx, cv, counter), incrementer(mtx, cv, counter), waiter(mtx, cv, counter));
  ASSERT(counter == 6);
  LOG("Wait with complex predicate test passed: OK (counter=%d)", counter);
}

async<void> run_all_tests() {
  co_await cv_reused_waiter_test<condition_variable_mt>();
  co_await cv_reused_waiter_test<condition_variable_st>();
  co_await cv_basic_test();
  co_await cv_notify_during_unlock_test();
  co_await cv_notify_all_test();
  co_await cv_multiple_waiters_test();
  co_await cv_spurious_wakeup_test();
  co_await cv_wait_with_predicate_test();
  co_await cv_wait_predicate_complex_test();
  co_await cv_producer_consumer_test();
}

int main() {
#ifndef CORO_DISABLE_EXCEPTION
  test_unlock_failure_cleanup<condition_variable_mt>();
  test_unlock_failure_cleanup<condition_variable_st>();
  test_unlock_failure_preserves_other_waiters<condition_variable_mt>();
  test_unlock_failure_preserves_other_waiters<condition_variable_st>();
  test_unlock_failure_during_notification_handoff();
#endif
  test_notification_from_internal_unlock();
  LOG("Condition Variable test init");
  executor_loop executor;
  run_all_tests().detach(executor, [&] {
    executor.stop();
  });
  executor.run_loop();
  check_coro_leak();
  return 0;
}
