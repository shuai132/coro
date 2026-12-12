/// config debug
#define CORO_DEBUG_PROMISE_LEAK
#include <memory>

#include "assert_def.h"
#include "coro.hpp"
#include "log.h"
#include "test_helpers.hpp"
#include "utils.hpp"

using namespace coro;

async<void> mutex_destroy_previous_guard(coro::mutex& mtx, std::unique_ptr<coro::mutex::lock_guard>& previous_guard, bool& completed) {
  auto guard = co_await mtx.scoped_lock();
  previous_guard.reset();
  ASSERT(mtx.is_locked());
  completed = true;
}

void mutex_guard_reentrant_destruction_test() {
  for (bool use_executor : {false, true}) {
    coro::mutex mtx;
    executor_poll executor;
    ASSERT(mtx.try_lock());
    auto previous_guard = std::make_unique<coro::mutex::lock_guard>(&mtx);
    bool completed = false;
    auto waiter = mutex_destroy_previous_guard(mtx, previous_guard, completed);
    if (use_executor) {
      spawn(executor, std::move(waiter));
      executor.poll_one();
    } else {
      waiter.current_coro_handle_.resume();
    }
    ASSERT(!completed);
    previous_guard->unlock();
    if (use_executor) {
      ASSERT(!completed);
      executor.poll_one();
    }
    ASSERT(completed);
    ASSERT(!previous_guard);
    ASSERT(!mtx.is_locked());
  }
  check_coro_leak();
}

async<void> mutex_test_sequential_tasks() {
  coro::mutex mtx;
  ASSERT(!mtx.is_locked());

  // RAII auto-unlock
  {
    auto guard = co_await mtx.scoped_lock();
    ASSERT(mtx.is_locked());
    co_await sleep(0ms);
    ASSERT(mtx.is_locked());
  }
  ASSERT(!mtx.is_locked());

  // Manual lock/unlock
  {
    co_await mtx.lock();
    ASSERT(mtx.is_locked());
    co_await sleep(0ms);
    mtx.unlock();
    ASSERT(!mtx.is_locked());
  }

  // Explicit guard.unlock()
  {
    auto guard = co_await mtx.scoped_lock();
    ASSERT(mtx.is_locked());
    guard.unlock();
    ASSERT(!mtx.is_locked());
  }
  ASSERT(!mtx.is_locked());
  LOG("Sequential mutex test: OK");
}

async<void> mutex_scheduled_waiter(coro::mutex& mtx, int& step) {
  auto guard = co_await mtx.scoped_lock();
  ASSERT(step == 1);
  step = 2;
  co_return;
}

void mutex_unlock_schedules_waiter_test() {
  executor_poll exec;
  coro::mutex mtx;
  int step = 0;

  auto driver = [](coro::mutex& m, int& st) -> async<void> {
    auto guard = co_await m.scoped_lock();
    co_await spawn_local(mutex_scheduled_waiter(m, st));
    ASSERT(st == 0);
    guard.unlock();
    // Unlock must schedule the waiter on the executor rather than resuming inline.
    ASSERT(st == 0);
    st = 1;
  }(mtx, step);

  spawn(exec, std::move(driver));
  while (exec.poll_one() > 0) {
  }
  ASSERT(step == 2);
  ASSERT(!mtx.is_locked());
  check_coro_leak();
  LOG("Mutex unlock schedules waiter test: OK");
}

async<void> mutex_contention_test() {
  coro::mutex mtx;
  int active = 0;
  int max_active = 0;
  int shared_counter = 0;

  auto worker = [](coro::mutex& m, int& act, int& max_act, int& counter, int iterations) -> async<void> {
    for (int i = 0; i < iterations; ++i) {
      auto guard = co_await m.scoped_lock();
      ++act;
      if (act > max_act) {
        max_act = act;
      }
      ASSERT(act == 1);
      int observed = counter;
      // Yield back to the executor while holding the lock to force contention.
      co_await sleep(0ms);
      ASSERT(act == 1);
      counter = observed + 1;
      --act;
    }
  };

  co_await when_all(worker(mtx, active, max_active, shared_counter, 15), worker(mtx, active, max_active, shared_counter, 15),
                    worker(mtx, active, max_active, shared_counter, 15));

  ASSERT(!mtx.is_locked());
  ASSERT(active == 0);
  ASSERT(max_active == 1);
  ASSERT(shared_counter == 45);
  LOG("Mutex contention test: OK");
}

async<void> mutex_guard_move_test() {
  coro::mutex mtx1;
  coro::mutex mtx2;
  coro::mutex::lock_guard guard;
  ASSERT(!guard.owns_lock() && !guard);
  guard = co_await mtx1.scoped_lock();
  ASSERT(guard.owns_lock() && static_cast<bool>(guard) && mtx1.is_locked());
  guard = co_await mtx2.scoped_lock();
  ASSERT(!mtx1.is_locked() && mtx2.is_locked() && guard.owns_lock());
  guard.unlock();
  ASSERT(!guard.owns_lock() && !mtx2.is_locked());
}

async<void> run_all_tests() {
  co_await mutex_guard_move_test();
  co_await mutex_test_sequential_tasks();
  co_await mutex_contention_test();
}

int main() {
  LOG("Mutex test init");
  mutex_guard_reentrant_destruction_test();
  mutex_unlock_schedules_waiter_test();
  executor_loop executor;
  run_all_tests().detach(executor, [&] {
    executor.stop();
  });
  executor.run_loop();
  check_coro_leak();
  return 0;
}
