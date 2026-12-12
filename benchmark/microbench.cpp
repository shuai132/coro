#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

#include "coro.hpp"

using namespace coro;
using namespace std::chrono_literals;

namespace {

using bench_clock = std::chrono::steady_clock;

template <typename Fn>
void run_bench(const char* name, std::size_t iterations, Fn&& fn) {
  auto start = bench_clock::now();
  fn(iterations);
  auto end = bench_clock::now();
  double total_ns = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
  double ns_per_op = total_ns / static_cast<double>(iterations);
  double mops = (ns_per_op > 0.0) ? (1000.0 / ns_per_op) : 0.0;
  std::printf("%-34s %10zu ops  %8.2f ms  %8.1f ns/op  %6.2f Mops/s\n", name, iterations, total_ns / 1e6, ns_per_op, mops);
}

async<int> leaf_value(int v) {
  co_return v + 1;
}

async<void> bench_nested_co_await(std::size_t iterations, std::uint64_t& sink) {
  std::uint64_t acc = 0;
  for (std::size_t i = 0; i < iterations; ++i) {
    acc += co_await leaf_value(static_cast<int>(i));
  }
  sink = acc;
}

void bench_executor_post_poll(std::size_t iterations) {
  executor_poll exec;
  std::size_t count = 0;
  for (std::size_t i = 0; i < iterations; ++i) {
    exec.post([&count] {
      ++count;
    });
    exec.poll_one();
  }
  if (count != iterations) {
    std::abort();
  }
}

async<void> bench_sleep_zero(std::size_t iterations) {
  for (std::size_t i = 0; i < iterations; ++i) {
    co_await sleep(0ns);
  }
}

async<void> bench_mutex_uncontended(std::size_t iterations, std::uint64_t& sink) {
  mutex mtx;
  std::uint64_t acc = 0;
  for (std::size_t i = 0; i < iterations; ++i) {
    auto guard = co_await mtx.scoped_lock();
    ++acc;
  }
  sink = acc;
}

template <typename Channel>
async<void> bench_channel_roundtrip(std::size_t iterations, std::uint64_t& sink) {
  Channel ch(64);
  std::uint64_t acc = 0;
  for (std::size_t i = 0; i < iterations; ++i) {
    co_await ch.send(static_cast<int>(i));
    auto val = co_await ch.recv();
    acc += *val;
  }
  sink = acc;
}

async<void> bench_wait_group_ready(std::size_t iterations) {
  wait_group wg;
  for (std::size_t i = 0; i < iterations; ++i) {
    co_await wg.wait();
  }
}

async<void> bench_event_ready(std::size_t iterations) {
  event evt(true);
  for (std::size_t i = 0; i < iterations; ++i) {
    co_await evt.wait();
  }
}

async<void> bench_when_all_variadic(std::size_t iterations, std::uint64_t& sink) {
  std::uint64_t acc = 0;
  for (std::size_t i = 0; i < iterations; ++i) {
    auto [a, b, c, d] = co_await when_all(leaf_value(1), leaf_value(2), leaf_value(3), leaf_value(4));
    acc += a + b + c + d;
  }
  sink = acc;
}

async<void> bench_when_all_vector(std::size_t iterations, std::uint64_t& sink) {
  std::uint64_t acc = 0;
  for (std::size_t i = 0; i < iterations; ++i) {
    std::vector<async<int>> tasks;
    tasks.reserve(4);
    for (int k = 1; k <= 4; ++k) {
      tasks.push_back(leaf_value(k));
    }
    auto results = co_await when_all(std::move(tasks));
    for (int v : results) {
      acc += v;
    }
  }
  sink = acc;
}

async<void> bench_async_scope(std::size_t iterations, std::uint64_t& sink) {
  std::uint64_t acc = 0;
  async_scope_st scope;
  for (std::size_t i = 0; i < iterations; ++i) {
    for (int k = 0; k < 4; ++k) {
      co_await scope.spawn_local([](std::uint64_t& total) -> async<void> {
        ++total;
        co_return;
      }(acc));
    }
    co_await scope.join();
  }
  sink = acc;
}

template <typename CoroFn>
void drive_coro(CoroFn&& fn) {
  executor_poll exec;
  bool done = false;
  fn().detach(exec, [&] {
    done = true;
  });
  while (!done) {
    exec.poll_one();
  }
}

}  // namespace

int main(int argc, char** argv) {
  std::size_t scale = 100000;
  if (argc > 1) {
    const auto parsed = std::strtoll(argv[1], nullptr, 10);
    // leaf_value adds one to an int index. Keep every input and result representable.
    if (parsed > (std::numeric_limits<int>::max)()) {
      std::fprintf(stderr, "scale exceeds the range of int\n");
      return 1;
    }
    if (parsed > 0) {
      scale = static_cast<std::size_t>(parsed);
    }
  }

#ifdef CORO_ENABLE_FRAME_CACHE
  std::printf("=== coro microbench (CORO_ENABLE_FRAME_CACHE=ON, scale=%zu) ===\n", scale);
#else
  std::printf("=== coro microbench (default, scale=%zu) ===\n", scale);
#endif

  volatile std::uint64_t sink = 0;
  std::uint64_t local_sink = 0;

  run_bench("nested co_await", scale, [&](std::size_t n) {
    drive_coro([&] {
      return bench_nested_co_await(n, local_sink);
    });
  });
  const auto count = static_cast<std::uint64_t>(scale);
  if (local_sink != count * (count + 1) / 2) {
    std::abort();
  }
  sink = local_sink;

  run_bench("executor_poll post+poll", scale, bench_executor_post_poll);

  run_bench("sleep(0ns) roundtrip", scale / 2 > 0 ? scale / 2 : 1, [&](std::size_t n) {
    drive_coro([&] {
      return bench_sleep_zero(n);
    });
  });

  run_bench("mutex scoped_lock (uncontended)", scale, [&](std::size_t n) {
    drive_coro([&] {
      return bench_mutex_uncontended(n, local_sink);
    });
  });
  sink = local_sink;

  run_bench("channel_st send+recv", scale, [&](std::size_t n) {
    drive_coro([&] {
      return bench_channel_roundtrip<channel_st<int>>(n, local_sink);
    });
  });
  if (local_sink != count * (count - 1) / 2) {
    std::abort();
  }
  sink = local_sink;

  run_bench("channel_mt send+recv", scale, [&](std::size_t n) {
    drive_coro([&] {
      return bench_channel_roundtrip<channel_mt<int>>(n, local_sink);
    });
  });
  if (local_sink != count * (count - 1) / 2) {
    std::abort();
  }
  sink = local_sink;

  run_bench("wait_group await_ready (ready)", scale, [&](std::size_t n) {
    drive_coro([&] {
      return bench_wait_group_ready(n);
    });
  });

  run_bench("event await_ready (set)", scale, [&](std::size_t n) {
    drive_coro([&] {
      return bench_event_ready(n);
    });
  });

  const std::size_t fanout_n = scale / 10 > 0 ? scale / 10 : 1;
  run_bench("when_all(4) variadic", fanout_n, [&](std::size_t n) {
    drive_coro([&] {
      return bench_when_all_variadic(n, local_sink);
    });
  });
  sink = local_sink;

  run_bench("when_all(4) vector", fanout_n, [&](std::size_t n) {
    drive_coro([&] {
      return bench_when_all_vector(n, local_sink);
    });
  });
  sink = local_sink;

  run_bench("async_scope_st(4) spawn+join", fanout_n, [&](std::size_t n) {
    drive_coro([&] {
      return bench_async_scope(n, local_sink);
    });
  });
  sink = local_sink;

  (void)sink;
  return 0;
}
