/// config debug
#define CORO_DEBUG_PROMISE_LEAK
#include <atomic>
#include <thread>
#include <vector>

#include "assert_def.h"
#include "coro.hpp"
#include "exception_mutex.hpp"
#include "log.h"
#include "registration_lifetime.hpp"
#include "test_helpers.hpp"
#include "utils.hpp"

using namespace coro;

void test_event_lock_failure() {
  static_assert(noexcept(std::declval<event_st&>().clear()));
  static_assert(noexcept(std::declval<const event_st&>().is_set()));
  static_assert(noexcept(std::declval<const event_mt&>().is_set()));
  static_assert(noexcept(std::declval<const event_mt&>().wait().await_ready()));
  static_assert(noexcept(std::declval<const event_st&>().wait().await_ready()));
  static_assert(!noexcept(std::declval<event_mt&>().clear()));
#ifndef CORO_DISABLE_EXCEPTION
  event_t<exception_mutex> event(true);
  expect_lock_failure([&] {
    event.clear();
  });
  ASSERT(event.is_set());
  event.clear();
  ASSERT(!event.is_set());
#endif
}

async<void> event_registration_lifetime(registration_lifetime_state& state) {
  event_t<registration_lifetime_mutex> event;
  state.trigger_unlock = 1;
  state.release = [&] {
    event.set();
  };
  state.armed = true;
  co_await event;
  state.completed = true;
}

// Test 1: Basic event - set wakes all waiters (covering both direct co_await and explicit .wait())
template <typename EVENT>
async<void> event_basic_test() {
  LOG("=== Basic Event Test ===");
  EVENT evt;
  ASSERT(!evt.is_set());

  int completed = 0;
  auto direct_waiter = [](EVENT& e, int& done) -> async<void> {
    co_await e;
    ++done;
  };
  auto explicit_waiter = [](const EVENT& e, int& done) -> async<void> {
    co_await e.wait();
    ++done;
  };
  auto trigger = [](EVENT& e, int& done) -> async<void> {
    ASSERT(done == 0);
    e.set();
    ASSERT(e.is_set());
    co_return;
  };

  co_await when_all(direct_waiter(evt, completed), explicit_waiter(evt, completed), direct_waiter(evt, completed), trigger(evt, completed));
  ASSERT(completed == 3);
  LOG("Basic test: OK");
}

// Test 2: Event already set - no suspend
template <typename EVENT>
async<void> event_already_set_test() {
  LOG("=== Event Already Set Test ===");
  EVENT evt;

  evt.set();
  ASSERT(evt.is_set());

  int completed = 0;
  auto waiter = [](const EVENT& e, int& done, bool use_wait) -> async<void> {
    if (use_wait) {
      co_await e.wait();
    } else {
      co_await e;
    }
    ++done;
  };

  co_await spawn_local(waiter(evt, completed, false));
  co_await spawn_local(waiter(evt, completed, true));
  co_await spawn_local(waiter(evt, completed, false));

  ASSERT(completed == 3);
  LOG("Already set test: OK");
}

// Test 3: Clear, re-set, and idempotent state transitions
template <typename EVENT>
async<void> event_clear_and_idempotent_test() {
  LOG("=== Clear and Idempotent State Test ===");
  EVENT evt;

  evt.set();
  evt.set();
  ASSERT(evt.is_set());
  co_await evt.wait();

  evt.clear();
  evt.clear();
  ASSERT(!evt.is_set());

  int completed = 0;
  auto waiter = [](EVENT& e, int& done) -> async<void> {
    co_await e;
    ++done;
  };
  auto trigger = [](EVENT& e, int& done) -> async<void> {
    ASSERT(done == 0);
    e.set();
    co_return;
  };

  co_await when_all(waiter(evt, completed), trigger(evt, completed));
  ASSERT(completed == 1);
  LOG("Clear and idempotent state test: OK");
}

// Test 4: Multiple set/clear cycles
template <typename EVENT>
async<void> event_multiple_cycles_test() {
  LOG("=== Multiple Cycles Test ===");
  EVENT evt;

  auto waiter = [](EVENT& e, int& done) -> async<void> {
    co_await e;
    ++done;
  };
  auto trigger = [](EVENT& e, int& done) -> async<void> {
    ASSERT(done == 0);
    e.set();
    co_return;
  };

  for (int cycle = 0; cycle < 3; ++cycle) {
    int completed = 0;
    co_await when_all(waiter(evt, completed), waiter(evt, completed), trigger(evt, completed));
    ASSERT(completed == 2);
    evt.clear();
    ASSERT(!evt.is_set());
  }

  LOG("Multiple cycles test: OK");
}

// Test 5: Many waiters stress test
async<void> event_many_waiters_test() {
  LOG("=== Many Waiters Stress Test ===");
  coro::event evt;

  constexpr int NUM_WAITERS = 100;
  int completed = 0;

  auto waiter = [](coro::event& e, int& done) -> async<void> {
    co_await e;
    ++done;
  };

  std::vector<async<void>> tasks;
  tasks.reserve(NUM_WAITERS + 1);
  for (int i = 0; i < NUM_WAITERS; ++i) {
    tasks.push_back(waiter(evt, completed));
  }
  tasks.push_back([](coro::event& e, int& done) -> async<void> {
    ASSERT(done == 0);
    e.set();
    co_return;
  }(evt, completed));

  co_await when_all(std::move(tasks));
  ASSERT(completed == NUM_WAITERS);
  LOG("Many waiters test: OK");
}

void event_multi_thread_test() {
  LOG("=== Multi-Threaded Event Test ===");
  coro::event evt;
  std::atomic<int> entered{0};
  std::atomic<int> completed{0};
  std::atomic<int> finished{0};

  test_helpers::executor_thread t1;
  test_helpers::executor_thread t2;

  auto waiter = [](coro::event& e, executor& exec, std::atomic<int>& reg, std::atomic<int>& done) -> async<void> {
    exec.post([&reg] {
      reg.fetch_add(1, std::memory_order_release);
    });
    co_await e;
    done.fetch_add(1, std::memory_order_release);
  };

  for (int i = 0; i < 6; ++i) {
    auto& target = (i % 2 == 0) ? t1.exec : t2.exec;
    waiter(evt, target, entered, completed).detach(target, [&] {
      if (finished.fetch_add(1, std::memory_order_acq_rel) + 1 == 6) {
        t1.stop();
        t2.stop();
      }
    });
  }

  ASSERT(test_helpers::wait_until_sync([&] {
    return entered.load(std::memory_order_acquire) == 6;
  }));
  ASSERT(completed.load(std::memory_order_acquire) == 0);

  evt.set();
  t1.join();
  t2.join();
  ASSERT(finished.load(std::memory_order_acquire) == 6);
  ASSERT(completed.load(std::memory_order_acquire) == 6);
  LOG("Multi-threaded event test: OK");
}

async<void> run_all_tests() {
  co_await event_basic_test<event>();
  co_await event_basic_test<event_st>();
  co_await event_already_set_test<event>();
  co_await event_already_set_test<event_st>();
  co_await event_clear_and_idempotent_test<event>();
  co_await event_clear_and_idempotent_test<event_st>();
  co_await event_multiple_cycles_test<event>();
  co_await event_multiple_cycles_test<event_st>();
  co_await event_many_waiters_test();

  LOG("\n=== All Event Tests Passed ===");
}

// Destruction after a ready wait must be safe even before joining the signaling thread.
void test_destroy_after_ready_wait() {
  std::thread worker;
  {
    event_mt evt;
    worker = std::thread([&evt] {
      evt.set();
    });
    ASSERT(test_helpers::wait_until_sync([&] {
      return evt.wait().await_ready();
    }));
  }
  worker.join();
}

int main() {
  test_destroy_after_ready_wait();
  test_event_lock_failure();
  check_registration_lifetime(event_registration_lifetime);
  event_multi_thread_test();
  LOG("Event test init");
  executor_loop executor;
  run_all_tests().detach(executor, [&] {
    executor.stop();
  });
  executor.run_loop();
  check_coro_leak();
  return 0;
}
