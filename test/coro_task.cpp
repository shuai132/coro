/// config debug
#define CORO_DEBUG_PROMISE_LEAK
// #define CORO_DISABLE_EXCEPTION
#include "log.h"
// #define CORO_DEBUG_LEAK_LOG LOG
// #define CORO_DEBUG_LIFECYCLE LOG

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "TimeCount.hpp"
#ifndef CORO_DISABLE_EXCEPTION
#include "alloc_hook.hpp"
#endif
#include "assert_def.h"
#include "coro/coro.hpp"
#include "coro/executor_loop.hpp"
#include "coro/time.hpp"
#include "test_helpers.hpp"
#include "utils.hpp"

using namespace coro;

static_assert(!std::is_default_constructible_v<executor_base>);
static_assert(std::is_base_of_v<executor_poll, executor_loop>);

#ifndef CORO_DISABLE_EXCEPTION
void test_alloc_hook_scope() {
  using namespace test_alloc_hook;
  scoped_guard outer;
  current.count_enabled = true;
  try {
    scoped_guard inner;
    ASSERT(!current.count_enabled);
    current.fail_enabled = true;
    throw std::bad_alloc();
  } catch (const std::bad_alloc&) {
    ASSERT(current.count_enabled);
    ASSERT(!current.fail_enabled);
  }
}

#ifdef CORO_ENABLE_FRAME_CACHE
void test_frame_cache_bound_and_reuse() {
  std::thread worker([] {
    using promise = awaitable_promise<void>;
    constexpr std::size_t size = CORO_FRAME_CACHE_MAX_BYTES;
    constexpr std::size_t slots = CORO_FRAME_CACHE_SLOTS;
    std::array<void*, slots> frames;
    for (auto& frame : frames) {
      frame = promise::operator new(size);
    }
    auto* overflow = promise::operator new(size);
    auto* large = promise::operator new(size + 1);
    for (auto* frame : frames) {
      promise::operator delete(frame, size);
    }
    promise::operator delete(overflow, size);

    auto take_cached_frame = [](std::size_t requested) {
      test_alloc_hook::scoped_guard guard;
      test_alloc_hook::current.fail_enabled = true;
      auto* frame = promise::operator new(requested);
      ASSERT(test_alloc_hook::current.fail_enabled);
      return frame;
    };
    for (auto* expected : frames) {
      ASSERT(take_cached_frame(size) == expected);
    }
    promise::operator delete(large, size + 1);
    for (std::size_t requested : {size, size + 1}) {
      bool failed = false;
      test_alloc_hook::scoped_guard guard;
      test_alloc_hook::current.fail_enabled = true;
      try {
        auto* frame = promise::operator new(requested);
        promise::operator delete(frame, requested);
      } catch (const std::bad_alloc&) {
        failed = true;
      }
      ASSERT(failed && !test_alloc_hook::current.fail_enabled);
    }
    for (auto* frame : frames) {
      promise::operator delete(frame, size);
    }
    if constexpr (size > 1) {
      auto* different_size = take_cached_frame(size - 1);
      promise::operator delete(different_size, size - 1);
      auto* reused = take_cached_frame(size - 1);
      ASSERT(reused == different_size);
      promise::operator delete(reused, size - 1);
    }
  });
  worker.join();
}

void test_frame_cache_prefers_exact_size() {
  if constexpr (CORO_FRAME_CACHE_SLOTS > 1 && CORO_FRAME_CACHE_MAX_BYTES > 1) {
    std::thread worker{[] {
      using promise = awaitable_promise<void>;
      constexpr std::size_t size = CORO_FRAME_CACHE_MAX_BYTES;
      auto* large = promise::operator new(size);
      auto* small_frame = promise::operator new(size - 1);
      promise::operator delete(large, size);
      promise::operator delete(small_frame, size - 1);
      test_alloc_hook::scoped_guard guard;
      test_alloc_hook::current.fail_enabled = true;
      auto* matched_small = promise::operator new(size - 1);
      ASSERT(matched_small == small_frame);
      promise::operator delete(matched_small, size - 1);
      auto* matched_large = promise::operator new(size);
      ASSERT(matched_large == large);
      ASSERT(test_alloc_hook::current.fail_enabled);
      promise::operator delete(matched_large, size);
    }};
    worker.join();
  }
}
#endif

#if defined(__cpp_rtti) || defined(_CPPRTTI)
template <typename EXECUTOR>
void test_inline_detach_allocation() {
  EXECUTOR target;
  executor_poll fallback;
  ASSERT(target.poll_one() == 0);
  for (bool stopped : {false, true}) {
    if (stopped) {
      target.stop();
    }
    bool completed = false;
    auto start = [](executor& expected, bool& done) -> async<void> {
      ASSERT(co_await current_executor() == &expected);
      done = true;
    };
    auto task = start(target, completed).bind_executor(target);
    {
      test_alloc_hook::scoped_guard guard;
      test_alloc_hook::current.count_enabled = true;
      task.detach(fallback);
      ASSERT(test_alloc_hook::current.count == 0);
    }
    ASSERT(completed && !task.current_coro_handle_);
    check_coro_leak();
  }
}
#endif

void test_repeated_post_reuses_callback_storage() {
  std::thread worker([] {
    executor_poll exec;
    int completed = 0;
    auto resource = std::make_shared<int>(42);
    std::weak_ptr<int> released = resource;
    exec.post([resource = std::move(resource)] {
      ASSERT(*resource == 42);
    });
    exec.poll_one();
    ASSERT(released.expired());
    auto post_one = [&] {
      exec.post([&completed] {
        ++completed;
      });
      exec.poll_one();
    };
    for (int i = 0; i < 8; ++i) {
      post_one();
    }
    test_alloc_hook::scoped_guard guard;
    test_alloc_hook::current.fail_enabled = true;
    post_one();
    ASSERT(test_alloc_hook::current.fail_enabled && completed == 9);
  });
  worker.join();
}

struct post_on_timer_cleanup {
  executor& exec_;
  bool& called_;

  post_on_timer_cleanup(executor& exec, bool& called) : exec_(exec), called_(called) {}

  ~post_on_timer_cleanup() {
    exec_.post([&called = called_] {
      called = true;
    });
  }
};

template <typename EXECUTOR>
void test_failed_timer_cleanup_reenters_executor(int allocations_before_failure = 0) {
  EXECUTOR exec;
  bool cleanup_called = false;
  auto resource = std::make_shared<post_on_timer_cleanup>(exec, cleanup_called);
  // Force heap storage: some std::function implementations retain small targets after a move.
  std::function<void()> callback = [resource = std::move(resource), padding = std::array<char, 128>{}] {
    (void)padding;
    ASSERT(false);
  };
  bool allocation_failed = false;
  std::atomic<bool> finished{false};
  std::thread worker([&] {
    test_alloc_hook::scoped_guard guard;
    test_alloc_hook::current.skip_before_fail = allocations_before_failure;
    test_alloc_hook::current.fail_enabled = true;
    try {
      exec.post_delayed_ns(std::move(callback), 0);
    } catch (const std::bad_alloc&) {
      allocation_failed = true;
    }
    finished.store(true, std::memory_order_release);
  });
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!finished.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  ASSERT(finished.load(std::memory_order_acquire));
  worker.join();
  ASSERT(allocation_failed);
  if constexpr (std::is_same_v<EXECUTOR, executor_poll>) {
    exec.poll_one();
  } else {
    exec.post([&exec] {
      exec.stop();
    });
    exec.run_loop();
  }
  ASSERT(cleanup_called);
}
#endif

struct reentrant_task_state {
  executor* exec_;
  std::atomic<bool> armed_{false};
  bool reenter_on_copy_;
  bool called_ = false;
  int cleanup_posts_ = 0;
};

struct reentrant_task_target {
  reentrant_task_state* state_;

  explicit reentrant_task_target(reentrant_task_state& state) noexcept : state_(&state) {}
  reentrant_task_target(const reentrant_task_target& other) noexcept : state_(other.state_) {
    if (state_->armed_.load(std::memory_order_acquire) && state_->reenter_on_copy_) {
      post_cleanup();
    }
  }
  ~reentrant_task_target() {
    if (state_->armed_.load(std::memory_order_acquire) && !state_->reenter_on_copy_) {
      post_cleanup();
    }
  }
  void operator()() const {
    state_->called_ = true;
  }

 private:
  void post_cleanup() const {
    state_->exec_->post([state = state_] {
      ++state->cleanup_posts_;
    });
  }
};

enum class queued_task_kind { posted, timed };

void test_loop_destruction_after_published_task(queued_task_kind kind) {
  for (int i = 0; i < 32; ++i) {
    auto loop = std::make_unique<executor_loop>();
    auto* exec = loop.get();
    std::thread producer([exec, kind] {
      auto finish = [exec] {
        exec->stop();
      };
      switch (kind) {
        case queued_task_kind::posted:
          exec->post(std::move(finish));
          break;
        case queued_task_kind::timed:
          exec->post_delayed_ns(std::move(finish), 0);
          break;
      }
    });
    loop->run_loop();
    // Publishing the final task must finish notification before the loop can consume it and return.
    loop.reset();
    producer.join();
  }
}

template <typename EXECUTOR>
void test_queued_callback_reenters_executor(queued_task_kind kind, bool reenter_on_copy) {
  EXECUTOR exec;
  reentrant_task_state state{&exec, false, reenter_on_copy};
  std::function<void()> callback{reentrant_task_target{state}};
  // A move can copy the small target even during insertion, before its first invocation.
  state.armed_.store(reenter_on_copy, std::memory_order_release);
  std::atomic<bool> finished{false};
  std::thread worker([&] {
    switch (kind) {
      case queued_task_kind::posted:
        exec.post(std::move(callback));
        break;
      case queued_task_kind::timed:
        exec.post_delayed_ns(std::move(callback), 0);
        break;
    }
    if constexpr (std::is_same_v<EXECUTOR, executor_loop>) {
      // The original callback can post cleanup during destruction. Enqueue stop one turn later
      // so that cleanup runs first; stop() no longer drains pending tasks.
      exec.post([&exec] {
        exec.post([&exec] {
          exec.stop();
        });
      });
    }
    // libc++ can retain a small target in the moved-from std::function.
    state.armed_.store(true, std::memory_order_release);
    if constexpr (std::is_same_v<EXECUTOR, executor_loop>) {
      exec.run_loop();
    } else {
      for (int i = 0; i < 16; ++i) {
        exec.poll_one();
      }
    }
    finished.store(true, std::memory_order_release);
  });
  auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!finished.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  ASSERT(finished.load(std::memory_order_acquire));
  worker.join();
  state.armed_.store(false, std::memory_order_release);
  ASSERT(state.called_);
  if (!reenter_on_copy) {
    ASSERT(state.cleanup_posts_ > 0);
  }
}

async<int> coro_fun(std::vector<std::thread>& worker_threads) {
  {
    LOG("sleep 40ms begin");
    TimeCount t;
    co_await sleep(40ms);
    co_await 0ms;
    co_await std::chrono::milliseconds(0);
    ASSERT(int(t.elapsed()) >= 40);
    LOG("sleep 40ms end: %d", (int)t.elapsed());
  }

  LOG("callback_awaiter begin");
  auto ret = co_await callback_awaiter<int>([&worker_threads](auto callback) {
    worker_threads.emplace_back([callback = std::move(callback)] {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      callback(123);
    });
  });
  ASSERT(ret == 123);
  LOG("callback_awaiter end");
  co_return ret;
}

async<void> coro_task(std::vector<std::thread>& worker_threads) {
  int ret = co_await coro_fun(worker_threads);
  LOG("coro_fun ret: %d", ret);
  ASSERT(ret == 123);
}

async<int> coro_task_int() {
  LOG("coro_task_int 1");
  co_return 1;
}

async<int> coro_task_exception([[maybe_unused]] bool rethrow = false) {
#ifndef CORO_DISABLE_EXCEPTION
  bool flag = false;
  try {
    auto v = co_await []() -> async<int> {
      throw std::runtime_error("coro_task_exception");
      co_return 1;
    }();
    co_return v;
  } catch (std::exception& e) {
    LOG("exception: %s", e.what());
    if (rethrow) {
      std::rethrow_exception(std::current_exception());
    }
    flag = true;
  }
  ASSERT(flag);
#endif

  co_return co_await []() -> async<int> {
    co_return 2;
  }();
}

async<void> loop_task(const char* tag, int ms) {
  int count = 3;
  while (count--) {
    TimeCount t;
    co_await std::chrono::milliseconds(ms);
    LOG("%s: %d, elapsed: %d", tag, ms, (int)t.elapsed());
    ASSERT(int(t.elapsed()) >= ms);
  }
}

void test_coro_lifecycle_on_loop() {
  executor_loop loop;
  std::vector<std::thread> worker_threads;
  int completed = 0;
  int expected = 0;
  auto mark_done = [&] {
    if (++completed == expected) {
      loop.stop();
    }
  };

  auto launch = [&](auto task) {
    ++expected;
    task.detach(loop, mark_done);
  };

  launch(loop_task("A", 10));
  launch(loop_task("B", 20));
  launch(loop_task("C", 30));
  launch(coro_task(worker_threads));

  ++expected;
  coro_task_int()
      .with_callback([&](int v) {
        ASSERT(v == 1);
        mark_done();
      })
      .detach(loop);

  ++expected;
  coro_task_exception().detach(loop, [&](int v) {
    LOG("coro_task_exception finished: %d", v);
    ASSERT(v == 2);
    mark_done();
  });

#ifndef CORO_DISABLE_EXCEPTION
  ++expected;
  bool exception_caught = false;
  coro_task_exception(true).detach(
      loop,
      [&](int) {
        ASSERT(false);
      },
      [&](const std::exception_ptr& e) {
        try {
          std::rethrow_exception(e);
        } catch (const std::runtime_error& err) {
          LOG("coro_task_exception(true) exception: %s", err.what());
          ASSERT(std::string_view(err.what()) == "coro_task_exception");
          exception_caught = true;
        }
        mark_done();
      });
#endif

  ++expected;
  [](executor* e) -> async<void> {
    ASSERT(e == co_await current_executor());
    TimeCount t;
    const auto ms = 20;
    co_await sleep(std::chrono::milliseconds(ms));
    LOG("%s: %d, elapsed: %d", "test_simple", ms, (int)t.elapsed());
    ASSERT(int(t.elapsed()) >= ms);
  }(&loop)
                         .detach(loop, mark_done);

  loop.run_loop();
  for (auto& thread : worker_threads) {
    thread.join();
  }
  ASSERT(completed == expected);
#ifndef CORO_DISABLE_EXCEPTION
  ASSERT(exception_caught);
#endif
}

void test_delayed_post_wakes_loop(bool existing_timer) {
  executor_loop executor;
  std::promise<void> started;
  std::promise<void> completed;
  auto completion = completed.get_future();
  if (existing_timer) {
    executor.post_delayed_ns([] {}, 1000000000);
  }
  executor.post([&] {
    started.set_value();
  });
  std::thread worker([&] {
    executor.run_loop();
  });
  started.get_future().wait();
  // Allow the loop to enter its empty-queue or existing-deadline wait.
  std::this_thread::sleep_for(20ms);
  executor.post_delayed_ns(
      [&] {
        completed.set_value();
      },
      10000000);
  bool completed_on_time = completion.wait_for(500ms) == std::future_status::ready;
  executor.stop();
  worker.join();
  ASSERT(completed_on_time);
}

void test_large_delayed_post() {
  for (uint64_t delay : {std::numeric_limits<uint64_t>::max(), static_cast<uint64_t>(std::chrono::nanoseconds::max().count())}) {
    executor_poll executor;
    bool called = false;
    executor.post_delayed_ns(
        [&called] {
          called = true;
        },
        delay);
    executor.poll_one();
    ASSERT(!called);
  }
}

struct timer_copy_state {
  bool reject_copies = false;
  bool called = false;
};

struct copy_sensitive_timer {
  timer_copy_state* state;

  explicit copy_sensitive_timer(timer_copy_state& value) : state(&value) {}
  copy_sensitive_timer(copy_sensitive_timer&&) noexcept = default;
  copy_sensitive_timer(const copy_sensitive_timer& other) : state(other.state) {
#ifndef CORO_DISABLE_EXCEPTION
    if (state->reject_copies) {
      throw std::runtime_error("queued timer callback copied");
    }
#else
    ASSERT(!state->reject_copies);
#endif
  }

  void operator()() {
    state->called = true;
  }
};

void test_poll_moves_delayed_callback() {
  executor_poll executor;
  timer_copy_state state;
  executor.post_delayed_ns(copy_sensitive_timer{state}, 0);
  state.reject_copies = true;
  bool copy_failed = false;
#ifndef CORO_DISABLE_EXCEPTION
  try {
#endif
    executor.poll_one();
#ifndef CORO_DISABLE_EXCEPTION
  } catch (const std::runtime_error&) {
    copy_failed = true;
  }
#endif
  ASSERT(!copy_failed);
  ASSERT(state.called);
}

template <typename BASE>
struct observed_shutdown_executor : BASE {
  std::atomic<bool> dispatch_started{false};
  std::atomic<bool> dispatch_finished{false};
  std::atomic<bool> release_dispatch{false};

  void dispatch(std::function<void()> fn) override {
    dispatch_started.store(true, std::memory_order_release);
    BASE::dispatch(std::move(fn));
    // Hold a producer inside dispatch after the stop callback can run.
    while (!release_dispatch.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    dispatch_finished.store(true, std::memory_order_release);
  }
};

template <typename BASE>
void test_delay_stop_finishes_with_executor(int wait_ms) {
  observed_shutdown_executor<BASE> executor;
  auto started = std::chrono::steady_clock::now();
  delay_stop(executor, wait_ms);
  if constexpr (std::is_same_v<BASE, executor_loop>) {
    executor.run_loop();
  } else {
    while (!executor.stopped()) {
      executor.poll_one();
      std::this_thread::yield();
    }
  }
  bool producer_active = executor.dispatch_started.load(std::memory_order_acquire) && !executor.dispatch_finished.load(std::memory_order_acquire);
  executor.release_dispatch.store(true, std::memory_order_release);
  if (executor.dispatch_started.load(std::memory_order_acquire)) {
    while (!executor.dispatch_finished.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  }
  ASSERT(!producer_active);
  if (wait_ms > 0) {
    ASSERT(std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(wait_ms));
  }
}

void test_stop_wakes_idle_loop() {
  for (int iteration = 0; iteration < 256; ++iteration) {
    executor_loop executor;
    std::atomic<bool> started{false};
    std::atomic<bool> finished{false};
    executor.post([&started] {
      started.store(true, std::memory_order_release);
    });
    std::thread worker([&] {
      executor.run_loop();
      finished.store(true, std::memory_order_release);
    });
    while (!started.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    executor.stop();
    auto deadline = std::chrono::steady_clock::now() + 500ms;
    while (!finished.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    bool stopped_on_time = finished.load(std::memory_order_acquire);
    if (!stopped_on_time) {
      // A second notification lets a lost-wakeup failure join cleanly.
      executor.stop();
    }
    worker.join();
    ASSERT(stopped_on_time);
  }
}

template <typename EXECUTOR>
void test_fixed_thread_dispatch_context() {
  EXECUTOR exec;
  executor& scheduler = exec;
  int called = 0;
  auto callback = [&] {
    ++called;
  };

  scheduler.dispatch(callback);
  ASSERT(called == 0);
  exec.poll_one();
  ASSERT(called == 1);

  // The fixed polling thread may dispatch inline even between poll_one() calls.
  scheduler.dispatch(callback);
  ASSERT(called == 2);
  std::thread producer([&] {
    scheduler.dispatch(callback);
  });
  producer.join();
  ASSERT(called == 2);
  exec.poll_one();
  ASSERT(called == 3);

  scheduler.post(callback);
  ASSERT(called == 3);
  exec.stop();
  exec.poll_one();
  ASSERT(called == 3);
  scheduler.dispatch(callback);
  ASSERT(called == 4);

  auto token = std::make_shared<int>(0);
  std::weak_ptr<int> retained = token;
  auto rejected = [token] {
    ASSERT(false);
  };
  scheduler.post(rejected);
  scheduler.post_delayed_ns(rejected, 0);
  std::thread stopped_producer([&] {
    scheduler.dispatch(rejected);
  });
  stopped_producer.join();
  token.reset();
  ASSERT(retained.use_count() == 1);  // Only the local callback retains the resource.
}

template <typename EXECUTOR>
void test_dispatch_after_driver_exit() {
  // Successive threads may reuse any previous driver's TLS storage.
  std::array<EXECUTOR, 16> executors;
  for (std::size_t i = 0; i < executors.size(); ++i) {
    std::thread driver([&, i] {
      ASSERT(executors[i].poll_one() == 0);
      executors[i].stop();
      for (std::size_t j = 0; j < i; ++j) {
        executors[j].dispatch([] {
          ASSERT(false);
        });
      }
    });
    driver.join();
  }
}

void test_loop_dispatch_after_stop() {
  executor_loop exec;
  executor& scheduler = exec;
  int called = 0;
  scheduler.dispatch([&] {
    auto callback = [&] {
      ++called;
    };
    scheduler.post(callback);
    scheduler.post_delayed_ns(callback, 0);
    exec.stop();
    scheduler.dispatch(callback);
    ASSERT(called == 1);
    scheduler.post([] {
      ASSERT(false);
    });
    scheduler.post_delayed_ns(
        [] {
          ASSERT(false);
        },
        0);
    std::thread producer([&] {
      scheduler.dispatch([] {
        ASSERT(false);
      });
      scheduler.post([] {
        ASSERT(false);
      });
    });
    producer.join();
  });
  ASSERT(called == 0);
  exec.run_loop();
  ASSERT(called == 1);
  scheduler.dispatch([&] {
    ++called;
  });
  ASSERT(called == 2);
}

void test_loop_keeps_fixed_thread() {
  executor_loop executor;
  executor.post([&] {
    executor.stop();
  });
  executor.run_loop();
  auto token = std::make_shared<int>(42);
  std::weak_ptr<int> retained = token;
  bool called = false;
  executor.dispatch([token, &called] {
    ASSERT(*token == 42);
    called = true;
  });
  ASSERT(called);
  token.reset();
  // Inline callbacks release captures even after run_loop() returns.
  ASSERT(retained.expired());
}

void test_nested_loop_preserves_thread_context() {
  executor_loop executor;
  int completed = 0;
  executor.post([&] {
    executor.post([&] {
      executor.stop();
    });
    executor.run_loop();
    // The enclosing run_loop() is still executing this accepted callback.
    executor.dispatch([&] {
      ++completed;
    });
    ASSERT(completed == 1);
    ++completed;
  });
  executor.run_loop();
  ASSERT(completed == 2);
}

void test_nested_distinct_loop_context() {
  executor_loop outer;
  executor_loop inner;
  int dispatched = 0;
  outer.post([&] {
    inner.post([&] {
      outer.dispatch([&] {
        ++dispatched;
      });
      ASSERT(dispatched == 1);
      inner.stop();
    });
    inner.run_loop();
    outer.dispatch([&] {
      ++dispatched;
    });
    ASSERT(dispatched == 2);
    outer.stop();
  });
  outer.run_loop();
  ASSERT(dispatched == 2);
}

#ifndef CORO_DISABLE_EXCEPTION
void test_loop_exception_keeps_fixed_thread() {
  executor_loop executor;
  executor.post([] {
    throw std::runtime_error("queued callback failed");
  });
  bool caught = false;
  try {
    executor.run_loop();
  } catch (const std::runtime_error&) {
    caught = true;
  }
  ASSERT(caught);
  bool called = false;
  executor.dispatch([&] {
    called = true;
  });
  ASSERT(called);
  executor.post([&] {
    executor.stop();
  });
  executor.run_loop();
  ASSERT(called);
}
#endif

void test_stopped_loop_skips_queued_work(bool stop_before_run) {
  std::weak_ptr<int> retained;
  {
    executor_loop exec;
    auto token = std::make_shared<int>(42);
    retained = token;
    if (!stop_before_run) {
      exec.post([&exec] {
        exec.post_delayed_ns(
            [] {
              ASSERT(false);
            },
            0);
        exec.stop();
      });
    }
    exec.post([token] {
      ASSERT(false);
    });
    if (stop_before_run) {
      exec.post_delayed_ns(
          [] {
            ASSERT(false);
          },
          0);
    }
    exec.post_delayed_ns(
        [token] {
          ASSERT(false);
        },
        200000000);
    token.reset();
    if (stop_before_run) {
      exec.stop();
    }
    exec.run_loop();
    exec.run_loop();
    // stop() leaves unexecuted callbacks owned by the executor until destruction.
    ASSERT(!retained.expired());
  }
  ASSERT(retained.expired());
}

void test_stop_wakes_loop_with_pending_timer() {
  executor_loop exec;
  std::atomic<bool> started{false};
  std::atomic<bool> finished{false};
  exec.post([&] {
    started.store(true, std::memory_order_release);
  });
  // A missed stop notification must time out before the timer can wake the loop.
  exec.post_delayed_ns(
      [] {
        ASSERT(false);
      },
      std::chrono::duration_cast<std::chrono::nanoseconds>(30s).count());
  std::thread worker([&] {
    exec.run_loop();
    finished.store(true, std::memory_order_release);
  });
  ASSERT(test_helpers::wait_until_sync([&] {
    return started.load(std::memory_order_acquire);
  }));
  std::this_thread::sleep_for(5ms);
  exec.stop();
  ASSERT(test_helpers::wait_until_sync([&] {
    return finished.load(std::memory_order_acquire);
  }));
  worker.join();
}

void test_post_racing_with_stop(bool delayed) {
  for (int iteration = 0; iteration < 64; ++iteration) {
    auto owner = std::make_unique<executor_loop>();
    auto& executor = *owner;
    auto token = std::make_shared<int>(42);
    std::weak_ptr<int> retained = token;
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::thread worker([&executor] {
      executor.run_loop();
    });
    std::vector<std::thread> producers;
    for (int producer = 0; producer < 4; ++producer) {
      producers.emplace_back([&] {
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }
        for (int task = 0; task < 64; ++task) {
          auto callback = [token] {
            ASSERT(*token == 42);
          };
          if (delayed) {
            executor.post_delayed_ns(std::move(callback), 0);
          } else {
            executor.post(std::move(callback));
          }
        }
      });
    }
    while (ready.load(std::memory_order_acquire) != 4) {
      std::this_thread::yield();
    }
    go.store(true, std::memory_order_release);
    std::this_thread::yield();
    executor.stop();
    worker.join();
    for (auto& producer : producers) {
      producer.join();
    }
    token.reset();
    owner.reset();
    ASSERT(retained.expired());
  }
}

template <typename EXECUTOR>
void test_executor_queue_fairness() {
  for (bool delayed_chain : {false, true}) {
    EXECUTOR exec;
    constexpr int limit = 32;
    int repeated = 0;
    int observed = -1;
    auto schedule = [&](std::function<void()> fn, bool delayed) {
      if (delayed) {
        exec.post_delayed_ns(std::move(fn), 0);
      } else {
        exec.post(std::move(fn));
      }
    };
    auto finish = [&] {
      if (repeated == limit && observed >= 0) {
        exec.stop();
      }
    };
    std::function<void()> repeat;
    repeat = [&] {
      ++repeated;
      if (repeated < limit) {
        schedule(repeat, delayed_chain);
      }
      finish();
    };
    schedule(repeat, delayed_chain);
    schedule(
        [&] {
          observed = repeated;
          finish();
        },
        !delayed_chain);
    if constexpr (std::is_same_v<EXECUTOR, executor_poll>) {
      for (int turn = 0; turn < limit * 2 && !exec.stopped(); ++turn) {
        exec.poll_one();
      }
    } else {
      exec.run_loop();
    }
    ASSERT(repeated == limit);
    ASSERT(observed >= 0);
    // An endlessly replenished queue must not prevent the other queue from running.
    ASSERT(observed < limit);
  }
}

struct forwarding_executor : executor {
  executor& target_;
  int dispatch_depth_ = 0;

  explicit forwarding_executor(executor& target) : target_(target) {}

  void dispatch(std::function<void()> fn) override {
    ++dispatch_depth_;
    // Distinct executor objects may dispatch inline on the same event loop.
    ASSERT(dispatch_depth_ <= 8);
    target_.dispatch(std::move(fn));
    --dispatch_depth_;
  }

  void post(std::function<void()> fn) override {
    target_.post(std::move(fn));
  }

  void post_delayed_ns(std::function<void()> fn, uint64_t delay_ns) override {
    target_.post_delayed_ns(std::move(fn), delay_ns);
  }
};

template <typename T>
async<T> shared_loop_child(executor& expected_executor, [[maybe_unused]] std::shared_ptr<int> frame_token, bool delayed, [[maybe_unused]] bool fail) {
  ASSERT(co_await current_executor() == &expected_executor);
  if (delayed) {
    co_await sleep(0ns);
  }
#ifndef CORO_DISABLE_EXCEPTION
  if (fail) {
    throw std::runtime_error("shared loop child failed");
  }
#endif
  if constexpr (!std::is_void_v<T>) {
    co_return 42;
  }
}

template <typename T>
async<T> nested_shared_loop_child(executor& current, executor& other, std::shared_ptr<int> frame_token, int depth, bool delayed, bool fail) {
  ASSERT(co_await current_executor() == &current);
  if (depth == 0) {
    co_return co_await shared_loop_child<T>(current, frame_token, delayed, fail);
  }
  if constexpr (std::is_void_v<T>) {
    co_await nested_shared_loop_child<T>(other, current, frame_token, depth - 1, delayed, fail).bind_executor(other);
  } else {
    ASSERT((co_await nested_shared_loop_child<T>(other, current, frame_token, depth - 1, delayed, fail).bind_executor(other)) == 42);
  }
  ASSERT(co_await current_executor() == &current);
  if constexpr (!std::is_void_v<T>) {
    co_return 42;
  }
}

template <typename T>
async<void> await_shared_loop_children(executor* parent_executor, executor& child_executor, bool delayed, bool fail) {
  auto frame_token = std::make_shared<int>(0);
  for (int iteration = 0; iteration < 32; ++iteration) {
    bool caught = false;
#ifndef CORO_DISABLE_EXCEPTION
    try {
#endif
      if constexpr (std::is_void_v<T>) {
        co_await shared_loop_child<T>(child_executor, frame_token, delayed, fail).bind_executor(child_executor);
      } else {
        ASSERT((co_await shared_loop_child<T>(child_executor, frame_token, delayed, fail).bind_executor(child_executor)) == 42);
      }
#ifndef CORO_DISABLE_EXCEPTION
    } catch (const std::runtime_error&) {
      caught = true;
    }
#endif
    ASSERT(caught == fail);
    ASSERT(frame_token.use_count() == 1);
    ASSERT(co_await current_executor() == parent_executor);
  }
  if (parent_executor) {
    bool caught = false;
#ifndef CORO_DISABLE_EXCEPTION
    try {
#endif
      if constexpr (std::is_void_v<T>) {
        co_await nested_shared_loop_child<T>(child_executor, *parent_executor, frame_token, 64, delayed, fail).bind_executor(child_executor);
      } else {
        ASSERT(
            (co_await nested_shared_loop_child<T>(child_executor, *parent_executor, frame_token, 64, delayed, fail).bind_executor(child_executor)) ==
            42);
      }
#ifndef CORO_DISABLE_EXCEPTION
    } catch (const std::runtime_error&) {
      caught = true;
    }
#endif
    ASSERT(caught == fail);
    ASSERT(frame_token.use_count() == 1);
    ASSERT(co_await current_executor() == parent_executor);
  }
}

template <typename T>
void test_executors_sharing_loop() {
  for (bool reverse : {false, true}) {
    for (bool delayed : {false, true}) {
      for (bool fail : {false, true}) {
#ifdef CORO_DISABLE_EXCEPTION
        if (fail) {
          continue;
        }
#endif
        executor_loop loop;
        forwarding_executor alias(loop);
        executor& parent = reverse ? static_cast<executor&>(alias) : loop;
        executor& child = reverse ? static_cast<executor&>(loop) : alias;
        bool completed = false;
        await_shared_loop_children<T>(&parent, child, delayed, fail).detach(parent, [&] {
          completed = true;
          loop.stop();
        });
        loop.run_loop();
        ASSERT(completed);
        ASSERT(alias.dispatch_depth_ == 0);
        check_coro_leak();
      }
    }
  }
}

template <typename T>
async<void> await_children_without_parent_executor(executor_loop& loop, executor& child_executor, bool delayed, bool fail) {
  co_await await_shared_loop_children<T>(nullptr, child_executor, delayed, fail);
  loop.stop();
}

template <typename T>
void test_bound_children_with_unbound_parent() {
  for (bool delayed : {false, true}) {
    for (bool fail : {false, true}) {
#ifdef CORO_DISABLE_EXCEPTION
      if (fail) {
        continue;
      }
#endif
      executor_loop loop;
      forwarding_executor child(loop);
      {
        auto task = await_children_without_parent_executor<T>(loop, child, delayed, fail);
        loop.post([&task] {
          task.current_coro_handle_.resume();
        });
        loop.run_loop();
        ASSERT(task.current_coro_handle_.done());
        task.await_resume();
        ASSERT(child.dispatch_depth_ == 0);
      }
      check_coro_leak();
    }
  }
}

void test_time_count_duration() {
  TimeCount<std::chrono::nanoseconds> timer;
  std::this_thread::sleep_for(2ms);
  auto before = timer.elapsed<std::chrono::nanoseconds>();
  auto default_elapsed = timer.elapsed();
  auto after = timer.elapsed<std::chrono::nanoseconds>();
  ASSERT(before <= default_elapsed && default_elapsed <= after);

  before = timer.elapsed();
  auto microseconds = timer.elapsed<std::chrono::microseconds>();
  after = timer.elapsed();
  ASSERT(before / 1000 <= microseconds && microseconds <= after / 1000);
}

void test_poll_one_ready_tasks() {
  static_assert(std::is_same_v<decltype(std::declval<executor_poll&>().poll_one()), std::size_t>);
  executor_poll exec;
  ASSERT(exec.poll_one() == 0);
  exec.post_delayed_ns(
      [] {
        ASSERT(false);
      },
      std::numeric_limits<uint64_t>::max());
  ASSERT(exec.poll_one() == 0);  // A future timer is pending, but is not ready.
  exec.post({});
  exec.post_delayed_ns({}, 0);
  int called = 0;
  exec.post([&] {
    ++called;
    exec.dispatch([&] {
      ++called;
    });
    exec.post([&] {
      ++called;
    });
  });
  exec.post([&] {
    ++called;
  });
  ASSERT(exec.poll_one() == 1);
  ASSERT(called == 2);  // Inline dispatch is part of the same queued task.
  ASSERT(exec.poll_one() == 1);
  ASSERT(called == 3);
  ASSERT(exec.poll_one() == 1);
  ASSERT(called == 4);
  exec.post({});
  ASSERT(exec.poll_one() == 0);
}

void test_poll_one_after_stop() {
  std::weak_ptr<int> retained;
  {
    executor_poll exec;
    auto token = std::make_shared<int>(42);
    retained = token;
    exec.post([token = std::move(token)] {
      ASSERT(false);
    });
    exec.stop();
    ASSERT(exec.poll_one() == 0);
    ASSERT(!retained.expired());
  }
  ASSERT(retained.expired());
}

async<void> poll_one_suspended_task(bool& completed) {
  co_await sleep(0ns);
  completed = true;
}

void test_poll_one_coroutine_steps() {
  executor_poll exec;
  bool completed = false;
  poll_one_suspended_task(completed).detach(exec);
  ASSERT(exec.poll_one() == 1);
  ASSERT(!completed);
  ASSERT(exec.poll_one() == 1);
  ASSERT(completed);
  ASSERT(exec.poll_one() == 0);
  check_coro_leak();
}

#ifndef CORO_DISABLE_EXCEPTION
void test_poll_one_callback_exception() {
  executor_poll exec;
  auto token = std::make_shared<int>(42);
  std::weak_ptr<int> retained = token;
  exec.post([token = std::move(token)] {
    ASSERT(*token == 42);
    throw std::runtime_error("poll callback failed");
  });
  bool completed = false;
  exec.post([&] {
    completed = true;
  });
  bool caught = false;
  try {
    (void)exec.poll_one();
  } catch (const std::runtime_error& error) {
    ASSERT(std::string_view(error.what()) == "poll callback failed");
    caught = true;
  }
  ASSERT(caught && !completed);
  ASSERT(retained.expired());
  ASSERT(exec.poll_one() == 1);
  ASSERT(completed);
  ASSERT(exec.poll_one() == 0);
}
#endif

template <typename EXECUTOR>
void test_empty_queued_callbacks() {
  EXECUTOR exec;
  bool completed = false;
  exec.post({});
  exec.post_delayed_ns({}, 0);
  exec.post([&] {
    exec.dispatch({});
    completed = true;
    exec.stop();
  });
  if constexpr (std::is_same_v<EXECUTOR, executor_loop>) {
    exec.run_loop();
  } else {
    for (int i = 0; i < 4; ++i) {
      exec.poll_one();
    }
  }
  ASSERT(completed);
}

void test_large_delayed_post_loop() {
  executor_loop exec;
  std::atomic<bool> started{false};
  std::atomic<bool> max_called{false};
  std::atomic<bool> wake_called{false};
  exec.post_delayed_ns(
      [&] {
        max_called.store(true, std::memory_order_release);
      },
      std::numeric_limits<uint64_t>::max());
  exec.post([&] {
    started.store(true, std::memory_order_release);
  });
  std::thread worker([&] {
    exec.run_loop();
  });
  while (!started.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(20ms);
  ASSERT(!max_called.load(std::memory_order_acquire));
  exec.post([&] {
    wake_called.store(true, std::memory_order_release);
    exec.stop();
  });
  auto deadline = std::chrono::steady_clock::now() + 500ms;
  while (!wake_called.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  exec.stop();
  worker.join();
  ASSERT(wake_called.load(std::memory_order_acquire));
  ASSERT(!max_called.load(std::memory_order_acquire));
}

void test_notification_observes_submission() {
  struct inspecting_executor : executor_loop {
    bool saw_post_ = false;
    bool saw_timer_ = false;

    void notify_waiters(bool stopping) override {
      if (!stopping) {
        saw_post_ = !task_queue_.empty();
        saw_timer_ = !delayed_task_queue_.empty();
      }
      executor_loop::notify_waiters(stopping);
    }
  };

  inspecting_executor exec;
  exec.post([] {});
  ASSERT(exec.saw_post_ && !exec.saw_timer_);
  ASSERT(exec.poll_one() == 1);
  exec.post_delayed_ns([] {}, 0);
  ASSERT(!exec.saw_post_ && exec.saw_timer_);
  ASSERT(exec.poll_one() == 1);
}

#ifndef CORO_DISABLE_EXCEPTION
// Run separately so a missing termination boundary fails without stopping the main suite.
int test_throwing_notification(bool timer) {
  struct throwing_executor : executor_poll {
    void notify_waiters(bool stopping) override {
      ASSERT(!stopping && task_queue_.size() + delayed_task_queue_.size() == 1);
      std::set_terminate([] {
        std::_Exit(std::current_exception() ? 0 : 1);
      });
      throw std::runtime_error("notification failed");
    }
  };
  try {
    throwing_executor exec;
    if (timer) {
      exec.post_delayed_ns([] {}, 0);
    } else {
      exec.post([] {});
    }
  } catch (...) {
    return 1;  // A committed callback must never look rejected.
  }
  return 1;
}
#endif

struct counting_notify_executor : executor_loop {
  std::atomic<int> notify_count{0};

 protected:
  void notify_waiters(bool stopping) override {
    if (!stopping) {
      notify_count.fetch_add(1, std::memory_order_relaxed);
    }
    executor_loop::notify_waiters(stopping);
  }
};

void test_later_delayed_post_skips_notify() {
  counting_notify_executor exec;
  exec.post_delayed_ns([] {}, 100000000);  // 100ms
  int after_first = exec.notify_count.load(std::memory_order_relaxed);
  exec.post_delayed_ns([] {}, 500000000);  // 500ms (later than top)
  int after_later = exec.notify_count.load(std::memory_order_relaxed);
  ASSERT(after_later == after_first);
  exec.post_delayed_ns([] {}, 10000000);  // 10ms (earlier than top)
  int after_earlier = exec.notify_count.load(std::memory_order_relaxed);
  ASSERT(after_earlier == after_first + 1);
}

void test_loop_waits_when_empty(bool timed) {
  executor_loop exec;
  std::atomic<bool> started{false};
  std::atomic<bool> called{false};
  std::atomic<bool> finished{false};
  std::thread worker([&] {
    started.store(true, std::memory_order_release);
    exec.run_loop();
    finished.store(true, std::memory_order_release);
  });
  while (!started.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(20ms);
  ASSERT(!finished.load(std::memory_order_acquire));
  auto callback = [&] {
    called.store(true, std::memory_order_release);
  };
  if (timed) {
    exec.post_delayed_ns(callback, 1000000);
  } else {
    exec.post(callback);
  }
  auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!called.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  ASSERT(called.load(std::memory_order_acquire));
  std::this_thread::sleep_for(20ms);
  ASSERT(!finished.load(std::memory_order_acquire));  // Exhausting the queue must keep waiting.
  exec.stop();
  worker.join();
}

int main([[maybe_unused]] int argc, [[maybe_unused]] char** argv) {
#ifndef CORO_DISABLE_EXCEPTION
  if (argc == 2) {
    const bool timer = std::strcmp(argv[1], "--throwing-notify-timer") == 0;
    ASSERT(timer || std::strcmp(argv[1], "--throwing-notify-post") == 0);
    return test_throwing_notification(timer);
  }
#endif
  test_loop_waits_when_empty(false);
  test_loop_waits_when_empty(true);
  test_loop_keeps_fixed_thread();
  test_poll_one_ready_tasks();
  test_poll_one_after_stop();
  test_poll_one_coroutine_steps();
#ifndef CORO_DISABLE_EXCEPTION
  test_poll_one_callback_exception();
#endif
  test_empty_queued_callbacks<executor_poll>();
  test_empty_queued_callbacks<executor_loop>();
  test_large_delayed_post_loop();
  test_later_delayed_post_skips_notify();
#if defined(CORO_ENABLE_FRAME_CACHE) && !defined(CORO_DISABLE_EXCEPTION)
  test_frame_cache_prefers_exact_size();
  test_frame_cache_bound_and_reuse();
#endif
  for (auto kind : {queued_task_kind::posted, queued_task_kind::timed}) {
    test_loop_destruction_after_published_task(kind);
    for (bool reenter_on_copy : {false, true}) {
      test_queued_callback_reenters_executor<executor_poll>(kind, reenter_on_copy);
      test_queued_callback_reenters_executor<executor_loop>(kind, reenter_on_copy);
    }
  }
  test_notification_observes_submission();
#ifndef CORO_DISABLE_EXCEPTION
  test_alloc_hook_scope();
#if defined(__cpp_rtti) || defined(_CPPRTTI)
  test_inline_detach_allocation<executor_poll>();
  test_inline_detach_allocation<executor_loop>();
#endif
  test_repeated_post_reuses_callback_storage();
  test_failed_timer_cleanup_reenters_executor<executor_poll>();
  test_failed_timer_cleanup_reenters_executor<executor_poll>(1);
  test_failed_timer_cleanup_reenters_executor<executor_loop>();
  test_failed_timer_cleanup_reenters_executor<executor_loop>(1);
#endif
  test_time_count_duration();
  test_bound_children_with_unbound_parent<int>();
  test_bound_children_with_unbound_parent<void>();
  test_executors_sharing_loop<int>();
  test_executors_sharing_loop<void>();
  for (int wait_ms : {-1, 0, 5}) {
    test_delay_stop_finishes_with_executor<executor_loop>(wait_ms);
    test_delay_stop_finishes_with_executor<executor_poll>(wait_ms);
  }
  LOG("init");
  test_executor_queue_fairness<executor_poll>();
  test_executor_queue_fairness<executor_loop>();
  test_poll_moves_delayed_callback();
  test_post_racing_with_stop(false);
  test_post_racing_with_stop(true);
  test_fixed_thread_dispatch_context<executor_poll>();
  test_fixed_thread_dispatch_context<executor_loop>();
  test_dispatch_after_driver_exit<executor_poll>();
  test_dispatch_after_driver_exit<executor_loop>();
  test_loop_dispatch_after_stop();
  test_nested_loop_preserves_thread_context();
  test_nested_distinct_loop_context();
#ifndef CORO_DISABLE_EXCEPTION
  test_loop_exception_keeps_fixed_thread();
#endif
  test_stopped_loop_skips_queued_work(true);
  test_stopped_loop_skips_queued_work(false);
  test_stop_wakes_loop_with_pending_timer();
  test_stop_wakes_idle_loop();
  test_large_delayed_post();
  test_delayed_post_wakes_loop(false);
  test_delayed_post_wakes_loop(true);
  test_coro_lifecycle_on_loop();
  check_coro_leak();
  return 0;
}
