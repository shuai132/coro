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

void test_semaphore_lock_failure() {
  static_assert(!noexcept(std::declval<counting_semaphore&>().try_acquire()));
  static_assert(!noexcept(std::declval<counting_semaphore&>().available()));
  static_assert(noexcept(std::declval<counting_semaphore_st&>().try_acquire()));
  static_assert(noexcept(std::declval<counting_semaphore_st&>().available()));
#ifndef CORO_DISABLE_EXCEPTION
  counting_semaphore_t<exception_mutex> sem(1, 1);
  expect_lock_failure([&] {
    (void)sem.try_acquire();
  });
  expect_lock_failure([&] {
    (void)sem.available();
  });
  auto acquiring = sem.acquire();
  expect_lock_failure([&] {
    (void)acquiring.await_ready();
  });
  ASSERT(sem.available() == 1);
  ASSERT(acquiring.await_ready());
  ASSERT(sem.available() == 0);
  sem.release();
  binary_semaphore_t<exception_mutex> binary(1);
  expect_lock_failure([&] {
    (void)binary.try_acquire();
  });
  expect_lock_failure([&] {
    (void)binary.available();
  });
  ASSERT(binary.try_acquire());
  binary.release();
#endif
}

async<void> semaphore_registration_lifetime(registration_lifetime_state& state) {
  counting_semaphore_t<registration_lifetime_mutex> semaphore(0, 1);
  state.release = [&] {
    semaphore.release();
  };
  state.armed = true;
  co_await semaphore.acquire();
  state.completed = true;
}

template <typename SEM>
async<void> semaphore_basic_and_try_acquire_test() {
  LOG("=== Basic & Try Acquire Semaphore Test ===");
  SEM sem(3);

  ASSERT(sem.available() == 3);
  co_await sem.acquire();
  ASSERT(sem.available() == 2);
  co_await sem.acquire(2);
  ASSERT(sem.available() == 0);
  ASSERT(!sem.try_acquire());

  sem.release();
  ASSERT(sem.available() == 1);
  ASSERT(sem.try_acquire());
  ASSERT(sem.available() == 0);

  sem.release(3);
  ASSERT(sem.available() == 3);
  LOG("Basic & try_acquire test: OK");
}

// Test FIFO behavior when the head waiter needs multiple permits
template <typename SEM>
void semaphore_fifo_waiter_test() {
  LOG("=== FIFO Waiter Test ===");
  executor_poll exec;
  SEM sem(0, 2);
  std::vector<int> order;

  auto first = [](SEM& s, std::vector<int>& out) -> async<void> {
    co_await s.acquire(2);
    out.push_back(1);
    s.release(2);
  };
  auto second = [](SEM& s, std::vector<int>& out) -> async<void> {
    co_await s.acquire();
    out.push_back(2);
    s.release();
  };

  spawn(exec, first(sem, order));
  spawn(exec, second(sem, order));
  while (exec.poll_one() > 0) {
  }
  ASSERT(order.empty());

  // Releasing 1 permit must not let the second waiter bypass the head waiter requesting 2 permits.
  sem.release();
  while (exec.poll_one() > 0) {
  }
  ASSERT(order.empty());
  ASSERT(sem.available() == 1);

  sem.release();
  while (exec.poll_one() > 0) {
  }
  ASSERT(order.size() == 2);
  ASSERT(order[0] == 1);
  ASSERT(order[1] == 2);
  ASSERT(sem.available() == 2);
  check_coro_leak();
  LOG("FIFO waiter test: OK");
}

async<void> binary_semaphore_test() {
  LOG("=== Binary Semaphore Test ===");
  binary_semaphore sem(1);

  ASSERT(sem.available() == 1);
  co_await sem.acquire();
  ASSERT(sem.available() == 0);
  ASSERT(!sem.try_acquire());

  sem.release();
  ASSERT(sem.available() == 1);
  LOG("Binary semaphore test: OK");
}

async<void> semaphore_scheduled_waiter(counting_semaphore& sem, int& step) {
  co_await sem.acquire();
  ASSERT(step == 1);
  step = 2;
}

void semaphore_release_schedules_waiter_test() {
  LOG("=== Release Schedules Waiter Test ===");
  executor_poll exec;
  counting_semaphore sem(0);
  int step = 0;

  auto driver = [](counting_semaphore& s, int& st) -> async<void> {
    co_await spawn_local(semaphore_scheduled_waiter(s, st));
    ASSERT(st == 0);
    s.release();
    // Release must schedule the waiter on the executor rather than resuming inline.
    ASSERT(st == 0);
    st = 1;
  }(sem, step);

  spawn(exec, std::move(driver));
  while (exec.poll_one() > 0) {
  }
  ASSERT(step == 2);
  check_coro_leak();
  LOG("Release schedules waiter test: OK");
}

// Test multiple waiters & bounded resource pooling
template <typename SEM>
async<void> semaphore_resource_pool_test() {
  LOG("=== Resource Pool Test ===");
  SEM sem(3);
  int max_concurrent = 0;
  int current_using = 0;
  int completed = 0;

  auto use_resource = [](SEM& s, int& cur, int& max_cur, int& done) -> async<void> {
    co_await s.acquire();
    ++cur;
    if (cur > max_cur) {
      max_cur = cur;
    }
    co_await sleep(0ms);
    --cur;
    s.release();
    ++done;
  };

  std::vector<async<void>> tasks;
  tasks.reserve(10);
  for (int i = 0; i < 10; ++i) {
    tasks.push_back(use_resource(sem, current_using, max_concurrent, completed));
  }
  co_await when_all(std::move(tasks));

  ASSERT(completed == 10);
  ASSERT(current_using == 0);
  ASSERT(max_concurrent == 3);
  ASSERT(sem.available() == 3);
  LOG("Resource pool test: OK (max_concurrent=%d)", max_concurrent);
}

async<void> run_all_tests() {
  co_await semaphore_basic_and_try_acquire_test<counting_semaphore>();
  co_await semaphore_basic_and_try_acquire_test<counting_semaphore_st>();
  co_await binary_semaphore_test();
  co_await semaphore_resource_pool_test<counting_semaphore>();
  co_await semaphore_resource_pool_test<counting_semaphore_st>();

  LOG("=== All Semaphore Tests Passed ===");
}

int main() {
  test_semaphore_lock_failure();
  check_registration_lifetime(semaphore_registration_lifetime);
  semaphore_fifo_waiter_test<counting_semaphore>();
  semaphore_fifo_waiter_test<counting_semaphore_st>();
  semaphore_release_schedules_waiter_test();
  LOG("Semaphore test init");
  executor_loop executor;
  run_all_tests().detach(executor, [&] {
    executor.stop();
  });
  executor.run_loop();
  check_coro_leak();
  return 0;
}
