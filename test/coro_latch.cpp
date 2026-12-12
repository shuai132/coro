/// config debug
#define CORO_DEBUG_PROMISE_LEAK
#include <atomic>
#include <thread>

#include "assert_def.h"
#include "coro.hpp"
#include "exception_mutex.hpp"
#include "log.h"
#include "test_helpers.hpp"
#include "utils.hpp"

using namespace coro;

void test_latch_lock_failure() {
  static_assert(noexcept(std::declval<const latch&>().try_wait()));
  static_assert(noexcept(std::declval<const latch_st&>().try_wait()));
  static_assert(noexcept(std::declval<const latch&>().get_count()));
  static_assert(noexcept(std::declval<const latch_st&>().get_count()));
  static_assert(noexcept(std::declval<const latch&>().wait().await_ready()));
  static_assert(noexcept(std::declval<const latch_st&>().wait().await_ready()));
#ifndef CORO_DISABLE_EXCEPTION
  latch_t<exception_mutex> latch(1);
  ASSERT(!latch.try_wait());
  ASSERT(latch.get_count() == 1);
  expect_lock_failure([&] {
    latch.count_down();
  });
  ASSERT(!latch.try_wait());
  latch.count_down();
  ASSERT(latch.try_wait());
#endif
}

template <typename LATCH>
async<void> latch_basic_test() {
  LOG("=== Basic Latch Test ===");
  LATCH ltc(3);

  ASSERT(!ltc.try_wait());
  ASSERT(ltc.get_count() == 3);
  ltc.count_down();
  ASSERT(!ltc.try_wait());
  ASSERT(ltc.get_count() == 2);
  ltc.count_down(0);
  ASSERT(!ltc.try_wait());
  ltc.count_down(2);
  ASSERT(ltc.get_count() == 0);
  ASSERT(ltc.try_wait());

  const LATCH& const_ltc = ltc;
  co_await const_ltc.wait();
  co_await const_ltc;

  LATCH zero_ltc(0);
  ASSERT(zero_ltc.try_wait());
  ASSERT(zero_ltc.get_count() == 0);
  co_await zero_ltc.wait();

  LOG("Basic test: OK");
  co_return;
}

template <typename LATCH>
async<void> latch_multiple_waiters_test() {
  LOG("=== Multiple Waiters Test ===");
  LATCH ltc(3);
  int completed = 0;

  auto waiter = [](LATCH& l, int& done) -> async<void> {
    co_await l;
    ++done;
    co_return;
  };

  auto trigger = [](LATCH& l, int& done) -> async<void> {
    ASSERT(done == 0);
    l.count_down(3);
    co_return;
  };

  co_await when_all(waiter(ltc, completed), waiter(ltc, completed), waiter(ltc, completed), trigger(ltc, completed));
  ASSERT(completed == 3);
  LOG("Multiple waiters test: OK");
  co_return;
}

template <typename LATCH>
async<void> latch_arrive_and_wait_test() {
  LOG("=== Arrive and Wait Test ===");
  LATCH ltc(3);
  int completed = 0;

  auto worker = [](LATCH& l, int& done) -> async<void> {
    co_await l.arrive_and_wait();
    ++done;
    co_return;
  };

  co_await when_all(worker(ltc, completed), worker(ltc, completed), worker(ltc, completed));
  ASSERT(completed == 3);
  ASSERT(ltc.try_wait());
  LOG("Arrive and wait test: OK");
  co_return;
}

void latch_multi_thread_test() {
  LOG("=== Multi-Threaded Latch Test ===");
  test_helpers::executor_thread t1;
  test_helpers::executor_thread t2;

  coro::latch ltc(4);
  std::atomic<int> completed{0};
  std::atomic<int> finished{0};

  auto worker = [](coro::latch& l, std::atomic<int>& done) -> async<void> {
    co_await l.arrive_and_wait();
    done.fetch_add(1, std::memory_order_release);
  };

  for (int i = 0; i < 4; ++i) {
    auto& target = (i % 2 == 0) ? t1.exec : t2.exec;
    worker(ltc, completed).detach(target, [&] {
      if (finished.fetch_add(1, std::memory_order_acq_rel) + 1 == 4) {
        t1.stop();
        t2.stop();
      }
    });
  }

  t1.join();
  t2.join();
  ASSERT(completed.load(std::memory_order_acquire) == 4);
  ASSERT(ltc.try_wait());
  LOG("Multi-threaded latch test: OK");
}

async<void> run_all_tests() {
  co_await latch_basic_test<latch>();
  co_await latch_basic_test<latch_st>();
  co_await latch_multiple_waiters_test<latch>();
  co_await latch_multiple_waiters_test<latch_st>();
  co_await latch_arrive_and_wait_test<latch>();
  co_await latch_arrive_and_wait_test<latch_st>();

  LOG("\n=== All Latch Tests Passed ===");
  co_return;
}

int main() {
  test_latch_lock_failure();
  latch_multi_thread_test();
  LOG("Latch test init");
  executor_loop executor;
  run_all_tests().detach(executor, [&] {
    executor.stop();
  });
  executor.run_loop();
  check_coro_leak();
  return 0;
}
