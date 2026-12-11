/// config debug
#define CORO_DEBUG_PROMISE_LEAK
#include <thread>

#include "coro.hpp"
#include "detail/assert_def.h"
#include "detail/log.h"
#include "detail/utils.hpp"
#include "exception_mutex.hpp"
#include "registration_lifetime.hpp"

using namespace coro;

void test_event_lock_failure() {
  static_assert(noexcept(std::declval<event_st&>().clear()));
  static_assert(noexcept(std::declval<const event_st&>().is_set()));
  static_assert(noexcept(std::declval<const event_mt&>().wait().await_ready()));
  static_assert(noexcept(std::declval<const event_st&>().wait().await_ready()));
  static_assert(!noexcept(std::declval<event_mt&>().clear()));
  static_assert(!noexcept(std::declval<const event_mt&>().is_set()));
#ifndef CORO_DISABLE_EXCEPTION
  event_t<exception_mutex> event(true);
  expect_lock_failure([&] {
    event.clear();
  });
  expect_lock_failure([&] {
    (void)event.is_set();
  });
  ASSERT(event.is_set());
  event.clear();
  ASSERT(!event.is_set());
#endif
}

async<void> wait_for_event_waiters(const int& completed, int expected) {
  auto deadline = std::chrono::steady_clock::now() + 5s;
  while (completed != expected && std::chrono::steady_clock::now() < deadline) {
    co_await sleep(1ms);
  }
  ASSERT(completed == expected);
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

// Test 1: Basic event - set wakes all waiters
async<void> event_basic_test() {
  LOG("=== Basic Event Test ===");
  coro::event evt;

  ASSERT(!evt.is_set());

  int completed = 0;
  auto waiter = [&]() -> async<void> {
    co_await evt;
    completed++;
    co_return;
  };

  co_await spawn_local(waiter());
  co_await spawn_local(waiter());
  co_await spawn_local(waiter());

  ASSERT(completed == 0);

  LOG("Setting event...");
  auto* exec = co_await current_executor();
  exec->post([] {
    // A busy executor must not make a timer stand in for waiter completion.
    std::this_thread::sleep_for(20ms);
  });
  evt.set();
  ASSERT(evt.is_set());

  co_await wait_for_event_waiters(completed, 3);

  LOG("Basic test: OK");
  co_return;
}

// Test 2: Event already set - no suspend
async<void> event_already_set_test() {
  LOG("=== Event Already Set Test ===");
  coro::event evt;

  evt.set();
  ASSERT(evt.is_set());

  // These should all return immediately without suspending
  int completed = 0;
  auto waiter = [&]() -> async<void> {
    co_await evt;
    completed++;
    co_return;
  };

  co_await spawn_local(waiter());
  co_await spawn_local(waiter());
  co_await spawn_local(waiter());

  ASSERT(completed == 3);

  LOG("Already set test: OK");
  co_return;
}

// Test 3: Clear and re-set
async<void> event_clear_reset_test() {
  LOG("=== Clear and Reset Test ===");
  coro::event evt;

  evt.set();
  ASSERT(evt.is_set());

  // Should proceed immediately
  co_await evt;

  LOG("Clearing event...");
  evt.clear();
  ASSERT(!evt.is_set());

  // This should block
  int completed = 0;
  auto waiter = [&]() -> async<void> {
    co_await evt;
    completed++;
    co_return;
  };

  co_await spawn_local(waiter());

  ASSERT(completed == 0);

  LOG("Setting event again...");
  evt.set();
  co_await wait_for_event_waiters(completed, 1);

  LOG("Clear and reset test: OK");
  co_return;
}

// Test 4: Repeated set/clear are idempotent state changes
async<void> event_idempotent_state_test() {
  LOG("=== Idempotent State Test ===");
  coro::event evt;

  evt.set();
  evt.set();
  ASSERT(evt.is_set());

  int completed = 0;
  auto waiter = [&]() -> async<void> {
    co_await evt;
    completed++;
    co_return;
  };

  co_await spawn_local(waiter());
  ASSERT(completed == 1);

  evt.clear();
  evt.clear();
  ASSERT(!evt.is_set());

  co_await spawn_local(waiter());
  ASSERT(completed == 1);

  evt.set();
  co_await wait_for_event_waiters(completed, 2);

  LOG("Idempotent state test: OK");
  co_return;
}

// Test 5: Direct co_await on event
async<void> event_direct_await_test() {
  LOG("=== Direct co_await Test ===");
  coro::event evt;

  int completed = 0;
  auto task = [&]() -> async<void> {
    co_await evt;  // Direct co_await without .wait()
    completed++;
    co_return;
  };

  co_await spawn_local(task());

  ASSERT(completed == 0);

  evt.set();
  co_await wait_for_event_waiters(completed, 1);

  LOG("Direct await test: OK");
  co_return;
}

// Test 6: Multiple set/clear cycles
async<void> event_multiple_cycles_test() {
  LOG("=== Multiple Cycles Test ===");
  coro::event evt;

  for (int cycle = 0; cycle < 3; ++cycle) {
    LOG("Cycle %d", cycle + 1);

    int completed = 0;
    auto waiter = [&]() -> async<void> {
      co_await evt;
      completed++;
      co_return;
    };

    co_await spawn_local(waiter());
    co_await spawn_local(waiter());

    ASSERT(completed == 0);

    evt.set();
    co_await wait_for_event_waiters(completed, 2);

    evt.clear();
    ASSERT(!evt.is_set());
  }

  LOG("Multiple cycles test: OK");
  co_return;
}

// Test 7: Many waiters stress test
async<void> event_many_waiters_test() {
  LOG("=== Many Waiters Stress Test ===");
  coro::event evt;

  constexpr int NUM_WAITERS = 100;
  int completed = 0;

  auto waiter = [&]() -> async<void> {
    co_await evt;
    completed++;
    co_return;
  };

  for (int i = 0; i < NUM_WAITERS; ++i) {
    co_await spawn_local(waiter());
  }

  ASSERT(completed == 0);

  LOG("Setting event to wake %d waiters...", NUM_WAITERS);
  evt.set();
  co_await wait_for_event_waiters(completed, NUM_WAITERS);

  LOG("Many waiters test: OK");
  co_return;
}

async<void> run_all_tests() {
  co_await event_basic_test();
  co_await event_already_set_test();
  co_await event_clear_reset_test();
  co_await event_idempotent_state_test();
  co_await event_direct_await_test();
  co_await event_multiple_cycles_test();
  co_await event_many_waiters_test();

  LOG("\n=== All Event Tests Passed ===");
  co_return;
}

int main() {
  test_event_lock_failure();
  check_registration_lifetime(event_registration_lifetime);
  LOG("Event test init");
  executor_loop executor;
  run_all_tests().detach(executor, [&] {
    executor.stop();
  });
  executor.run_loop();
  check_coro_leak();
  return 0;
}
