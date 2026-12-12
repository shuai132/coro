/// config debug
#define CORO_DEBUG_PROMISE_LEAK
#include <vector>

#include "assert_def.h"
#include "coro.hpp"
#include "exception_mutex.hpp"
#include "log.h"
#include "registration_lifetime.hpp"
#include "utils.hpp"

using namespace coro;

void test_wait_group_lock_failure() {
  static_assert(noexcept(std::declval<wait_group&>().wait().await_ready()));
  static_assert(noexcept(std::declval<wait_group_st&>().wait().await_ready()));
  static_assert(noexcept(std::declval<const wait_group&>().get_count()));
  static_assert(noexcept(std::declval<const wait_group_st&>().get_count()));
#ifndef CORO_DISABLE_EXCEPTION
  wait_group_t<exception_mutex> group;
  auto waiting = group.wait();
  ASSERT(waiting.await_ready());
  ASSERT(group.get_count() == 0);
  expect_lock_failure([&] {
    group.add(1);
  });
  ASSERT(group.get_count() == 0);
#endif
}

async<void> wait_group_registration_lifetime(registration_lifetime_state& state) {
  wait_group_t<registration_lifetime_mutex> group;
  group.add(1);
  state.trigger_unlock = 1;
  state.release = [&] {
    group.done();
  };
  state.armed = true;
  co_await group;
  state.completed = true;
}

template <typename WG>
async<void> worker_task(WG& wg, int& completed, int yields) {
  for (int i = 0; i < yields; ++i) {
    co_await sleep(0ms);
  }
  ++completed;
  wg.done();
}

// Test sequential done() and negative delta
template <typename WG>
async<void> wait_group_counter_ops_test() {
  LOG("=== Counter Ops Wait Group Test ===");
  WG wg;

  wg.add(3);
  ASSERT(wg.get_count() == 3);
  wg.done();
  ASSERT(wg.get_count() == 2);
  wg.done();
  ASSERT(wg.get_count() == 1);
  wg.done();
  ASSERT(wg.get_count() == 0);
  co_await wg.wait();

  wg.add(10);
  ASSERT(wg.get_count() == 10);
  wg.add(-5);
  ASSERT(wg.get_count() == 5);
  wg.add(-5);
  ASSERT(wg.get_count() == 0);
  co_await wg.wait();
}

// Test multiple waiters waking cleanly without timing assumptions or dangling references
template <typename WG>
async<void> wait_group_multiple_waiters_test() {
  LOG("=== Multiple Waiters Test ===");
  WG wg;
  wg.add(2);
  int woken = 0;

  auto waiter = [](WG& group, int& count) -> async<void> {
    co_await group.wait();
    ++count;
  };
  auto completer = [](WG& group, int& count) -> async<void> {
    co_await sleep(0ms);
    ASSERT(count == 0);
    group.done();
    co_await sleep(0ms);
    ASSERT(count == 0);
    group.done();
  };

  co_await when_all(waiter(wg, woken), waiter(wg, woken), waiter(wg, woken), completer(wg, woken));
  ASSERT(woken == 3);
  ASSERT(wg.get_count() == 0);
}

// Test incremental add and concurrent workers
template <typename WG>
async<void> wait_group_concurrent_and_incremental_test() {
  LOG("=== Concurrent & Incremental Wait Group Test ===");
  WG wg;
  int completed = 0;
  constexpr int num_workers = 8;

  for (int i = 0; i < num_workers; ++i) {
    wg.add(1);
    co_await spawn_local(worker_task(wg, completed, 1 + (i % 3)));
  }

  ASSERT(wg.get_count() > 0);
  co_await wg.wait();
  ASSERT(completed == num_workers);
  ASSERT(wg.get_count() == 0);
}

// Test reusing wait_group across multiple batches
template <typename WG>
async<void> wait_group_reuse_test() {
  LOG("=== Reuse Wait Group Test ===");
  WG wg;
  int completed = 0;

  wg.add(3);
  for (int i = 0; i < 3; ++i) {
    co_await spawn_local(worker_task(wg, completed, 1));
  }
  co_await wg.wait();
  ASSERT(completed == 3);
  ASSERT(wg.get_count() == 0);

  wg.add(2);
  for (int i = 0; i < 2; ++i) {
    co_await spawn_local(worker_task(wg, completed, 1));
  }
  co_await wg.wait();
  ASSERT(completed == 5);
  ASSERT(wg.get_count() == 0);
}

template <typename WG>
async<void> run_suite() {
  co_await wait_group_counter_ops_test<WG>();
  co_await wait_group_multiple_waiters_test<WG>();
  co_await wait_group_concurrent_and_incremental_test<WG>();
  co_await wait_group_reuse_test<WG>();
}

async<void> run_all_tests() {
  co_await run_suite<wait_group>();
  co_await run_suite<wait_group_st>();
  LOG("=== All Wait Group Tests Passed! ===");
}

int main() {
  test_wait_group_lock_failure();
  check_registration_lifetime(wait_group_registration_lifetime);
  LOG("Wait Group test init");
  executor_loop executor;
  run_all_tests().detach(executor, [&] {
    executor.stop();
  });
  executor.run_loop();
  check_coro_leak();
  return 0;
}
