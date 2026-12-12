/// config debug
#define CORO_DEBUG_PROMISE_LEAK
#include <atomic>
#include <thread>
#include <vector>

#include "assert_def.h"
#include "coro.hpp"
#include "log.h"
#include "utils.hpp"

using namespace coro;

template <typename TASK_FACTORY>
void run_mt_workers(int thread_count, int tasks_per_thread, TASK_FACTORY&& make_task) {
  const int total_tasks = thread_count * tasks_per_thread;
  std::atomic<int> completed{0};
  std::vector<executor_loop> executors(static_cast<size_t>(thread_count));
  std::vector<std::thread> threads;
  threads.reserve(static_cast<size_t>(thread_count));

  for (int i = 0; i < thread_count; ++i) {
    threads.emplace_back([&, i] {
      auto& executor = executors[static_cast<size_t>(i)];
      for (int j = 0; j < tasks_per_thread; ++j) {
        int task_id = i * tasks_per_thread + j;
        make_task(task_id).detach(executor, [&] {
          if (completed.fetch_add(1, std::memory_order_acq_rel) + 1 == total_tasks) {
            for (auto& exec : executors) {
              exec.stop();
            }
          }
        });
      }
      executor.run_loop();
    });
  }

  for (auto& t : threads) {
    t.join();
  }
  ASSERT(completed.load(std::memory_order_acquire) == total_tasks);
}

async<void> semaphore_mt_resource_pool_worker(counting_semaphore& sem, std::atomic<int>& max_concurrent, std::atomic<int>& current_using,
                                              std::atomic<int>& total_runs) {
  co_await sem.acquire();

  int cur = current_using.fetch_add(1, std::memory_order_acq_rel) + 1;
  int expected = max_concurrent.load(std::memory_order_relaxed);
  while (cur > expected && !max_concurrent.compare_exchange_weak(expected, cur, std::memory_order_relaxed)) {
  }

  co_await sleep(0ms);
  total_runs.fetch_add(1, std::memory_order_relaxed);
  current_using.fetch_sub(1, std::memory_order_acq_rel);
  sem.release();
}

async<void> producer(counting_semaphore& empty_slots, counting_semaphore& filled_slots, std::atomic<int>& produced, int count) {
  for (int i = 0; i < count; ++i) {
    co_await empty_slots.acquire();
    produced.fetch_add(1, std::memory_order_relaxed);
    filled_slots.release();
    co_await sleep(0ms);
  }
}

async<void> consumer(counting_semaphore& empty_slots, counting_semaphore& filled_slots, std::atomic<int>& consumed, int count) {
  for (int i = 0; i < count; ++i) {
    co_await filled_slots.acquire();
    consumed.fetch_add(1, std::memory_order_relaxed);
    empty_slots.release();
    co_await sleep(0ms);
  }
}

async<void> semaphore_mt_binary_worker(binary_semaphore& sem, std::atomic<int>& active, std::atomic<int>& max_concurrent, std::atomic<int>& total_ops,
                                       int iterations) {
  for (int i = 0; i < iterations; ++i) {
    co_await sem.acquire();
    int cur = active.fetch_add(1, std::memory_order_acq_rel) + 1;
    int expected = max_concurrent.load(std::memory_order_relaxed);
    while (cur > expected && !max_concurrent.compare_exchange_weak(expected, cur, std::memory_order_relaxed)) {
    }
    ASSERT(cur == 1);
    co_await sleep(0ms);
    total_ops.fetch_add(1, std::memory_order_relaxed);
    active.fetch_sub(1, std::memory_order_acq_rel);
    sem.release();
  }
}

void run_resource_pool_test() {
  LOG("=== Multi-threaded Resource Pool Test ===");
  counting_semaphore sem(5);
  std::atomic<int> max_concurrent{0};
  std::atomic<int> current_using{0};
  std::atomic<int> total_runs{0};

  constexpr int THREAD_COUNT = 8;
  constexpr int TASKS_PER_THREAD = 8;
  run_mt_workers(THREAD_COUNT, TASKS_PER_THREAD, [&](int) {
    return semaphore_mt_resource_pool_worker(sem, max_concurrent, current_using, total_runs);
  });

  ASSERT(total_runs.load(std::memory_order_acquire) == THREAD_COUNT * TASKS_PER_THREAD);
  ASSERT(current_using.load(std::memory_order_acquire) == 0);
  ASSERT(max_concurrent.load(std::memory_order_acquire) >= 1);
  ASSERT(max_concurrent.load(std::memory_order_acquire) <= 5);
  ASSERT(sem.available() == 5);
  LOG("Resource pool test: OK (max_concurrent=%d)", max_concurrent.load());
}

void run_producer_consumer_test() {
  LOG("=== Multi-threaded Producer-Consumer Test ===");
  constexpr int BUFFER_SIZE = 5;
  constexpr int ITEM_COUNT = 40;

  counting_semaphore empty_slots(BUFFER_SIZE);
  counting_semaphore filled_slots(0);
  std::atomic<int> produced{0};
  std::atomic<int> consumed{0};

  std::vector<executor_loop> executors(2);
  std::thread t_prod([&] {
    producer(empty_slots, filled_slots, produced, ITEM_COUNT).detach(executors[0], [&] {
      executors[0].stop();
    });
    executors[0].run_loop();
  });
  std::thread t_cons([&] {
    consumer(empty_slots, filled_slots, consumed, ITEM_COUNT).detach(executors[1], [&] {
      executors[1].stop();
    });
    executors[1].run_loop();
  });

  t_prod.join();
  t_cons.join();

  ASSERT(produced.load(std::memory_order_acquire) == ITEM_COUNT);
  ASSERT(consumed.load(std::memory_order_acquire) == ITEM_COUNT);
  ASSERT(empty_slots.available() == BUFFER_SIZE);
  ASSERT(filled_slots.available() == 0);
  LOG("Producer-consumer test: OK");
}

void run_binary_semaphore_test() {
  LOG("=== Multi-threaded Binary Semaphore Test ===");
  binary_semaphore sem(1);
  std::atomic<int> active{0};
  std::atomic<int> max_concurrent{0};
  std::atomic<int> total_ops{0};

  constexpr int THREAD_COUNT = 8;
  constexpr int ITERATIONS = 15;
  run_mt_workers(THREAD_COUNT, 1, [&](int) {
    return semaphore_mt_binary_worker(sem, active, max_concurrent, total_ops, ITERATIONS);
  });

  ASSERT(max_concurrent.load(std::memory_order_acquire) == 1);
  ASSERT(active.load(std::memory_order_acquire) == 0);
  ASSERT(total_ops.load(std::memory_order_acquire) == THREAD_COUNT * ITERATIONS);
  ASSERT(sem.available() == 1);
  LOG("Binary semaphore test: OK");
}

int main() {
  LOG("Semaphore multi-threaded test init");

  run_resource_pool_test();
  run_producer_consumer_test();
  run_binary_semaphore_test();

  LOG("=== All Multi-threaded Semaphore Tests Passed ===");
  check_coro_leak();
  return 0;
}
