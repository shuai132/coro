/// config debug
#define CORO_DEBUG_PROMISE_LEAK
#include <atomic>
#include <thread>
#include <vector>

#include "assert_def.h"
#include "coro.hpp"
#include "log.h"
#include "test_helpers.hpp"
#include "utils.hpp"

using namespace coro;

async<void> worker_task_mt(wait_group& wg, std::atomic<int>& completed, executor& expected_exec, std::thread::id expected_tid) {
  ASSERT(std::this_thread::get_id() == expected_tid);
  ASSERT(co_await current_executor() == &expected_exec);

  co_await sleep(0ms);

  ASSERT(std::this_thread::get_id() == expected_tid);
  ASSERT(co_await current_executor() == &expected_exec);

  completed.fetch_add(1, std::memory_order_release);
  wg.done();
}

// Test multiple waiters on different threads
async<void> wait_group_multiple_waiters_mt_test(executor& exec1, executor& exec2, std::thread::id exec1_tid, std::thread::id exec2_tid) {
  LOG("=== Multiple Waiters Multi-Thread Test ===");
  wait_group wg;
  wait_group waiters_done;
  std::atomic<int> waiters_entered{0};
  std::atomic<int> waiter_completed{0};
  std::atomic<int> workers_completed{0};

  wg.add(4);
  waiters_done.add(4);

  auto waiter_task = [](wait_group& group, wait_group& done_group, std::atomic<int>& entered, std::atomic<int>& completed, executor& expected_exec,
                        std::thread::id expected_tid) -> async<void> {
    ASSERT(std::this_thread::get_id() == expected_tid);
    ASSERT(co_await current_executor() == &expected_exec);

    expected_exec.post([&entered] {
      entered.fetch_add(1, std::memory_order_release);
    });
    co_await group.wait();

    ASSERT(std::this_thread::get_id() == expected_tid);
    ASSERT(co_await current_executor() == &expected_exec);
    co_await sleep(0ms);
    completed.fetch_add(1, std::memory_order_release);
    done_group.done();
  };

  spawn(exec1, waiter_task(wg, waiters_done, waiters_entered, waiter_completed, exec1, exec1_tid));
  spawn(exec2, waiter_task(wg, waiters_done, waiters_entered, waiter_completed, exec2, exec2_tid));
  spawn(exec1, waiter_task(wg, waiters_done, waiters_entered, waiter_completed, exec1, exec1_tid));
  spawn(exec2, waiter_task(wg, waiters_done, waiters_entered, waiter_completed, exec2, exec2_tid));

  co_await test_helpers::wait_until([&] {
    return waiters_entered.load(std::memory_order_acquire) == 4;
  });
  ASSERT(waiter_completed.load(std::memory_order_acquire) == 0);

  co_await when_all(worker_task_mt(wg, workers_completed, exec1, exec1_tid).bind_executor(exec1),
                    worker_task_mt(wg, workers_completed, exec2, exec2_tid).bind_executor(exec2),
                    worker_task_mt(wg, workers_completed, exec1, exec1_tid).bind_executor(exec1),
                    worker_task_mt(wg, workers_completed, exec2, exec2_tid).bind_executor(exec2));

  co_await waiters_done.wait();

  ASSERT(workers_completed.load(std::memory_order_acquire) == 4);
  ASSERT(waiter_completed.load(std::memory_order_acquire) == 4);
  ASSERT(wg.get_count() == 0);
  LOG("=== Multiple Waiters Multi-Thread Test PASSED ===");
}

// Test concurrent add/done operations from different threads (no reference-capture UAF)
async<void> wait_group_concurrent_operations_test(executor& exec1, executor& exec2, std::thread::id exec1_tid, std::thread::id exec2_tid) {
  LOG("=== Concurrent Operations Test ===");
  wait_group wg;
  std::atomic<int> tasks_started{0};
  std::atomic<int> tasks_completed{0};

  auto dynamic_worker = [](wait_group& group, std::atomic<int>& started, std::atomic<int>& completed, int iterations, executor& expected_exec,
                           std::thread::id expected_tid) -> async<void> {
    for (int i = 0; i < iterations; ++i) {
      group.add(1);
      started.fetch_add(1, std::memory_order_release);

      ASSERT(std::this_thread::get_id() == expected_tid);
      ASSERT(co_await current_executor() == &expected_exec);

      co_await sleep(0ms);
      completed.fetch_add(1, std::memory_order_release);
      group.done();

      ASSERT(std::this_thread::get_id() == expected_tid);
    }
    group.done();
  };

  wg.add(2);
  auto w1 = dynamic_worker(wg, tasks_started, tasks_completed, 10, exec1, exec1_tid).bind_executor(exec1);
  auto w2 = dynamic_worker(wg, tasks_started, tasks_completed, 10, exec2, exec2_tid).bind_executor(exec2);
  auto observer = [](wait_group& group) -> async<void> {
    co_await group.wait();
  }(wg);

  co_await when_all(std::move(w1), std::move(w2), std::move(observer));

  ASSERT(tasks_started.load(std::memory_order_acquire) == 20);
  ASSERT(tasks_completed.load(std::memory_order_acquire) == 20);
  ASSERT(wg.get_count() == 0);
  LOG("=== Concurrent Operations Test PASSED ===");
}

// Test heavy concurrent load across threads
async<void> wait_group_stress_test(executor& exec1, executor& exec2, std::thread::id exec1_tid, std::thread::id exec2_tid) {
  LOG("=== Stress Test ===");
  wait_group wg;
  std::atomic<int> completed{0};

  constexpr int num_workers = 24;
  wg.add(num_workers);

  for (int i = 0; i < num_workers; ++i) {
    executor& exec = (i % 2 == 0) ? exec1 : exec2;
    std::thread::id tid = (i % 2 == 0) ? exec1_tid : exec2_tid;
    spawn(exec, worker_task_mt(wg, completed, exec, tid));
  }

  co_await wg.wait();
  ASSERT(completed.load(std::memory_order_acquire) == num_workers);
  ASSERT(wg.get_count() == 0);
  LOG("=== Stress Test PASSED ===");
}

// Test reusing wait_group across multiple batches with different threads
async<void> wait_group_reuse_mt_test(executor& exec1, executor& exec2, std::thread::id exec1_tid, std::thread::id exec2_tid) {
  LOG("=== Reuse Multi-Thread Test ===");
  wait_group wg;
  std::atomic<int> completed{0};

  wg.add(4);
  spawn(exec1, worker_task_mt(wg, completed, exec1, exec1_tid));
  spawn(exec2, worker_task_mt(wg, completed, exec2, exec2_tid));
  spawn(exec1, worker_task_mt(wg, completed, exec1, exec1_tid));
  spawn(exec2, worker_task_mt(wg, completed, exec2, exec2_tid));
  co_await wg.wait();
  ASSERT(completed.load(std::memory_order_acquire) == 4);
  ASSERT(wg.get_count() == 0);

  wg.add(3);
  spawn(exec1, worker_task_mt(wg, completed, exec1, exec1_tid));
  spawn(exec1, worker_task_mt(wg, completed, exec1, exec1_tid));
  spawn(exec2, worker_task_mt(wg, completed, exec2, exec2_tid));
  co_await wg.wait();
  ASSERT(completed.load(std::memory_order_acquire) == 7);
  ASSERT(wg.get_count() == 0);

  wg.add(2);
  spawn(exec2, worker_task_mt(wg, completed, exec2, exec2_tid));
  spawn(exec2, worker_task_mt(wg, completed, exec2, exec2_tid));
  co_await wg.wait();
  ASSERT(completed.load(std::memory_order_acquire) == 9);
  ASSERT(wg.get_count() == 0);
  LOG("=== Reuse Multi-Thread Test PASSED ===");
}

async<void> run_all_tests(executor& exec1, executor& exec2, std::thread::id exec1_tid, std::thread::id exec2_tid) {
  co_await wait_group_multiple_waiters_mt_test(exec1, exec2, exec1_tid, exec2_tid);
  co_await wait_group_concurrent_operations_test(exec1, exec2, exec1_tid, exec2_tid);
  co_await wait_group_stress_test(exec1, exec2, exec1_tid, exec2_tid);
  co_await wait_group_reuse_mt_test(exec1, exec2, exec1_tid, exec2_tid);
  LOG("=== All Wait Group Multi-Thread Tests PASSED! ===");
}

// Destruction after a ready wait must be safe even before joining the signaling thread.
void test_destroy_after_ready_wait() {
  std::thread worker;
  {
    wait_group_mt wg;
    wg.add(1);
    worker = std::thread([&wg] {
      wg.done();
    });
    ASSERT(test_helpers::wait_until_sync([&] {
      return wg.wait().await_ready();
    }));
  }
  worker.join();
}

int main() {
  test_destroy_after_ready_wait();
  LOG("Wait Group Multi-Thread test init");

  {
    test_helpers::executor_thread t1;
    test_helpers::executor_thread t2;
    test_helpers::executor_thread t3;

    run_all_tests(t1.exec, t2.exec, t1.tid, t2.tid).detach(t3.exec, [&] {
      t1.stop();
      t2.stop();
      t3.stop();
    });

    t1.join();
    t2.join();
    t3.join();
  }

  check_coro_leak();
  return 0;
}
