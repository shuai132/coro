#define CORO_DEBUG_PROMISE_LEAK
#include <atomic>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "coro.hpp"
#include "detail/assert_def.h"
#include "detail/log.h"
#include "detail/utils.hpp"

using namespace coro;

async<void> test_empty_scope() {
  async_scope scope;
  ASSERT(scope.pending() == 0);
  co_await scope.join();
  ASSERT(scope.pending() == 0);
}

async<void> test_basic_spawn_and_join() {
  auto* exec = co_await current_executor();
  async_scope scope;
  int sum = 0;

  for (int i = 1; i <= 5; ++i) {
    scope.spawn(*exec, [](int& total, int value) -> async<void> {
      co_await sleep(std::chrono::milliseconds(value * 5));
      total += value;
    }(sum, i));
  }

  ASSERT(scope.pending() > 0);
  co_await scope.join();
  ASSERT(scope.pending() == 0);
  ASSERT(sum == 15);
}

async<void> test_spawn_local_and_value_tasks() {
  async_scope scope;
  int completed = 0;

  // Both void and non-void tasks are accepted by async_scope.
  co_await scope.spawn_local([](int& cnt) -> async<int> {
    co_await sleep(10ms);
    ++cnt;
    co_return 42;
  }(completed));

  co_await scope.spawn_local([](int& cnt) -> async<void> {
    co_await sleep(5ms);
    ++cnt;
  }(completed));

  co_await scope.join();
  ASSERT(completed == 2);
  ASSERT(scope.pending() == 0);
}

async<void> test_scope_reuse_after_join() {
  async_scope scope;
  int count = 0;

  co_await scope.spawn_local([](int& c) -> async<void> {
    co_await sleep(5ms);
    ++c;
  }(count));
  co_await scope.join();
  ASSERT(count == 1);

  co_await scope.spawn_local([](int& c) -> async<void> {
    co_await sleep(5ms);
    ++c;
  }(count));
  co_await scope.join();
  ASSERT(count == 2);
}

async<void> test_single_thread_scope() {
  async_scope_st scope;
  int count = 0;

  for (int i = 0; i < 4; ++i) {
    co_await scope.spawn_local([](int& c) -> async<void> {
      co_await sleep(5ms);
      ++c;
    }(count));
  }

  co_await scope.join();
  ASSERT(count == 4);
  ASSERT(scope.pending() == 0);
}

#ifndef CORO_DISABLE_EXCEPTION
async<void> test_scope_exception_propagation() {
  async_scope scope;
  int finished = 0;

  co_await scope.spawn_local([](int& done) -> async<void> {
    co_await sleep(5ms);
    ++done;
    throw std::runtime_error("scoped boom");
  }(finished));

  co_await scope.spawn_local([](int& done) -> async<void> {
    co_await sleep(20ms);
    ++done;
  }(finished));

  bool caught = false;
  try {
    co_await scope.join();
  } catch (const std::runtime_error& e) {
    ASSERT(std::string(e.what()) == "scoped boom");
    caught = true;
  }

  // join() must wait for all sibling tasks before rethrowing.
  ASSERT(caught);
  ASSERT(finished == 2);
  ASSERT(scope.pending() == 0);

  // Exception state is cleared after join(), allowing reuse.
  co_await scope.spawn_local([](int& done) -> async<void> {
    ++done;
    co_return;
  }(finished));
  co_await scope.join();
  ASSERT(finished == 3);
}
#endif

void test_scope_with_stopped_executor() {
  executor_poll exec;
  exec.stop();

  async_scope scope;
  bool started = false;
  scope.spawn(exec, [](bool& s) -> async<void> {
    s = true;
    co_return;
  }(started));

  // Rejected task must not leave pending count > 0 or leak its coroutine frame.
  ASSERT(!started);
  ASSERT(scope.pending() == 0);
}

void test_scope_multi_thread() {
  executor_loop exec1;
  executor_loop exec2;
  std::thread t1([&] {
    exec1.run_loop();
  });
  std::thread t2([&] {
    exec2.run_loop();
  });

  std::atomic<int> counter{0};
  auto driver = [&]() -> async<void> {
    async_scope_mt scope;
    for (int i = 0; i < 20; ++i) {
      auto& target = (i % 2 == 0) ? exec1 : exec2;
      scope.spawn(target, [](std::atomic<int>& cnt) -> async<void> {
        co_await sleep(2ms);
        cnt.fetch_add(1, std::memory_order_relaxed);
      }(counter));
    }
    co_await scope.join();
    ASSERT(counter.load(std::memory_order_relaxed) == 20);
    ASSERT(scope.pending() == 0);
  };

  driver().detach(exec1, [&] {
    exec1.stop();
    exec2.stop();
  });

  t1.join();
  t2.join();
}

async<void> run_all_tests() {
  co_await test_empty_scope();
  co_await test_basic_spawn_and_join();
  co_await test_spawn_local_and_value_tasks();
  co_await test_scope_reuse_after_join();
  co_await test_single_thread_scope();
#ifndef CORO_DISABLE_EXCEPTION
  co_await test_scope_exception_propagation();
#endif
}

int main() {
  LOG("async_scope test init");
  test_scope_with_stopped_executor();
  test_scope_multi_thread();

  executor_loop executor;
  run_all_tests().detach(executor, [&] {
    executor.stop();
  });
  executor.run_loop();
  check_coro_leak();
  LOG("async_scope test passed");
  return 0;
}
