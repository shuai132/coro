/// config debug
#define CORO_DEBUG_PROMISE_LEAK
#include <algorithm>
#include <atomic>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include "assert_def.h"
#include "coro.hpp"
#include "log.h"
#include "test_helpers.hpp"
#include "utils.hpp"

using namespace coro;

async<void> mutex_task(coro::mutex& mtx, std::atomic<int>& shared_counter, executor& expected_exec, std::thread::id expected_tid) {
  ASSERT(std::this_thread::get_id() == expected_tid);
  ASSERT(co_await current_executor() == &expected_exec);

  for (int i = 0; i < 20; ++i) {
    auto guard = co_await mtx.scoped_lock();
    ASSERT(co_await current_executor() == &expected_exec);
    ASSERT(std::this_thread::get_id() == expected_tid);

    int temp = shared_counter.load(std::memory_order_relaxed);
    co_await sleep(0ms);
    ASSERT(co_await current_executor() == &expected_exec);
    ASSERT(std::this_thread::get_id() == expected_tid);

    shared_counter.store(temp + 1, std::memory_order_relaxed);
  }

  ASSERT(co_await current_executor() == &expected_exec);
  ASSERT(std::this_thread::get_id() == expected_tid);
}

async<int> directly_bound_child(executor& expected_exec, std::thread::id expected_tid, bool delayed, [[maybe_unused]] bool failure = false) {
  ASSERT(co_await current_executor() == &expected_exec);
  ASSERT(std::this_thread::get_id() == expected_tid);
  if (delayed) {
    co_await sleep(0ms);
  }
  ASSERT(std::this_thread::get_id() == expected_tid);
#ifndef CORO_DISABLE_EXCEPTION
  if (failure) {
    throw std::runtime_error("bound child failure");
  }
#endif
  co_return 42;
}

async<void> test_direct_executor_binding(executor& child_exec, executor& parent_exec, std::thread::id child_tid, std::thread::id parent_tid) {
  ASSERT(co_await current_executor() == &parent_exec);
  ASSERT(std::this_thread::get_id() == parent_tid);
  for (bool delayed : {false, true}) {
    int result = co_await directly_bound_child(child_exec, child_tid, delayed).bind_executor(child_exec);
    ASSERT(result == 42);
    ASSERT(co_await current_executor() == &parent_exec);
    ASSERT(std::this_thread::get_id() == parent_tid);

    auto values = co_await when_all(directly_bound_child(child_exec, child_tid, delayed).bind_executor(child_exec),
                                    directly_bound_child(parent_exec, parent_tid, delayed));
    ASSERT(std::get<0>(values) == 42 && std::get<1>(values) == 42);
    ASSERT(co_await current_executor() == &parent_exec);
    ASSERT(std::this_thread::get_id() == parent_tid);

    auto first = co_await when_any(directly_bound_child(child_exec, child_tid, delayed).bind_executor(child_exec));
    ASSERT(first.index == 0 && first.get<0>() == 42);
    ASSERT(co_await current_executor() == &parent_exec);
    ASSERT(std::this_thread::get_id() == parent_tid);
  }
#ifndef CORO_DISABLE_EXCEPTION
  bool caught = false;
  try {
    co_await directly_bound_child(child_exec, child_tid, true, true).bind_executor(child_exec);
  } catch (const std::runtime_error& error) {
    ASSERT(std::string_view(error.what()) == "bound child failure");
    caught = true;
  }
  ASSERT(caught);
  ASSERT(co_await current_executor() == &parent_exec);
  ASSERT(std::this_thread::get_id() == parent_tid);
#endif
}

async<void> run_mutex_test(executor& exec1, executor& exec2, std::thread::id exec1_tid, std::thread::id exec2_tid) {
  LOG("=== Testing Mutex Across Threads ===");
  coro::mutex mtx;
  std::atomic<int> shared_counter{0};

  auto task1 = mutex_task(mtx, shared_counter, exec1, exec1_tid).bind_executor(exec1);
  auto task2 = mutex_task(mtx, shared_counter, exec2, exec2_tid).bind_executor(exec2);
  co_await when_all(std::move(task1), std::move(task2));

  ASSERT(shared_counter.load(std::memory_order_acquire) == 40);
  LOG("=== Mutex Multi-Thread Test PASSED ===");
}

async<void> channel_producer(channel_mt<int>& ch, int producer_id, int num_items, executor& expected_exec, std::thread::id expected_tid) {
  ASSERT(std::this_thread::get_id() == expected_tid);
  ASSERT(co_await current_executor() == &expected_exec);

  for (int i = 0; i < num_items; ++i) {
    int value = producer_id * 1000 + i;
    bool success = co_await ch.send(value);
    ASSERT(co_await current_executor() == &expected_exec);
    ASSERT(std::this_thread::get_id() == expected_tid);
    ASSERT(success);
    co_await sleep(0ms);
    ASSERT(co_await current_executor() == &expected_exec);
    ASSERT(std::this_thread::get_id() == expected_tid);
  }
}

async<void> channel_consumer(channel_mt<int>& ch, std::vector<int>& received_values, int expected_count, executor& expected_exec,
                             std::thread::id expected_tid) {
  ASSERT(co_await current_executor() == &expected_exec);
  ASSERT(std::this_thread::get_id() == expected_tid);

  while (true) {
    auto value = co_await ch.recv();
    ASSERT(co_await current_executor() == &expected_exec);
    ASSERT(std::this_thread::get_id() == expected_tid);
    if (!value.has_value()) {
      break;
    }
    received_values.push_back(*value);
    co_await sleep(0ms);
    ASSERT(co_await current_executor() == &expected_exec);
    ASSERT(std::this_thread::get_id() == expected_tid);
    if (expected_count > 0 && received_values.size() >= static_cast<size_t>(expected_count)) {
      break;
    }
  }
}

async<void> run_channel_test(executor& exec1, executor& exec2, std::thread::id exec1_tid, std::thread::id exec2_tid) {
  LOG("=== Testing Channel Across Threads ===");

  // Test 1: Unbuffered channel (capacity = 0), 2 producers x 2 consumers
  {
    channel_mt<int> ch(0);
    std::vector<int> received1, received2;

    auto producer1 = channel_producer(ch, 1, 5, exec1, exec1_tid).bind_executor(exec1);
    auto producer2 = channel_producer(ch, 2, 5, exec2, exec2_tid).bind_executor(exec2);
    auto consumer1 = channel_consumer(ch, received1, 5, exec1, exec1_tid).bind_executor(exec1);
    auto consumer2 = channel_consumer(ch, received2, 5, exec2, exec2_tid).bind_executor(exec2);

    co_await when_all(std::move(producer1), std::move(producer2), std::move(consumer1), std::move(consumer2));
    ch.close();

    std::vector<int> combined = received1;
    combined.insert(combined.end(), received2.begin(), received2.end());
    std::sort(combined.begin(), combined.end());
    const std::vector<int> expected = {1000, 1001, 1002, 1003, 1004, 2000, 2001, 2002, 2003, 2004};
    ASSERT(combined == expected);
  }

  // Test 2: Buffered channel (capacity = 3), single producer/consumer preserves order
  {
    channel_mt<int> ch(3);
    std::vector<int> received;

    auto producer = channel_producer(ch, 3, 10, exec1, exec1_tid).bind_executor(exec1);
    auto consumer = channel_consumer(ch, received, 10, exec2, exec2_tid).bind_executor(exec2);

    co_await when_all(std::move(producer), std::move(consumer));
    ch.close();

    ASSERT(received.size() == 10);
    for (size_t i = 0; i < received.size(); ++i) {
      ASSERT(received[i] == 3000 + static_cast<int>(i));
    }
  }

  // Test 3: Multiple producers, single consumer
  {
    channel_mt<int> ch(5);
    std::vector<int> received;

    auto producer1 = channel_producer(ch, 4, 8, exec1, exec1_tid).bind_executor(exec1);
    auto producer2 = channel_producer(ch, 5, 8, exec2, exec2_tid).bind_executor(exec2);
    auto producer3 = channel_producer(ch, 6, 8, exec1, exec1_tid).bind_executor(exec1);
    auto consumer = channel_consumer(ch, received, 24, exec2, exec2_tid).bind_executor(exec2);

    co_await when_all(std::move(producer1), std::move(producer2), std::move(producer3), std::move(consumer));
    ch.close();

    std::sort(received.begin(), received.end());
    std::vector<int> expected;
    expected.reserve(24);
    for (int p : {4, 5, 6}) {
      for (int i = 0; i < 8; ++i) {
        expected.push_back(p * 1000 + i);
      }
    }
    ASSERT(received == expected);
  }

  LOG("=== Channel Multi-Thread Test PASSED ===");
}

int main() {
  LOG("Multi-thread test init");

  {
    test_helpers::executor_thread t1;
    test_helpers::executor_thread t2;
    test_helpers::executor_thread t3;

    auto test_coro = [](executor& exec1, executor& exec2, std::thread::id exec1_tid, std::thread::id exec2_tid) -> async<void> {
      co_await test_direct_executor_binding(exec2, exec1, exec2_tid, exec1_tid).bind_executor(exec1);
      co_await run_mutex_test(exec1, exec2, exec1_tid, exec2_tid);
      co_await run_channel_test(exec1, exec2, exec1_tid, exec2_tid);
    }(t1.exec, t2.exec, t1.tid, t2.tid);

    test_coro.detach(t3.exec, [&] {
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
