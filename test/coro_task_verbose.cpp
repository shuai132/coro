#define CORO_DEBUG_PROMISE_LEAK
// clang-format off
#include "log.h"
// clang-format on

#include <stdexcept>
#include <string_view>

#include "assert_def.h"
#include "coro/coro.hpp"
#include "coro/executor_poll.hpp"
#include "coro/when.hpp"
#include "utils.hpp"

using namespace coro;

async<int> leaf_value(int v) {
  co_return v * 2;
}

async<int> nested_value(int v) {
  int inner = co_await leaf_value(v);
  co_return inner + 1;
}

async<void> nested_void(int& out) {
  auto [a, b] = co_await when_all(nested_value(3), leaf_value(5));
  out = a + b;
}

#ifndef CORO_DISABLE_EXCEPTION
async<int> throwing_value() {
  throw std::runtime_error("verbose_lifecycle_error");
  co_return 0;
}
#endif

int main() {
  executor_poll executor;
  int result = 0;
  bool done = false;

  nested_void(result).detach(executor, [&] {
    done = true;
  });

#ifndef CORO_DISABLE_EXCEPTION
  bool caught = false;
  throwing_value().detach(
      executor,
      [&](int) {
        ASSERT(false);
      },
      [&](const std::exception_ptr& ep) {
        try {
          std::rethrow_exception(ep);
        } catch (const std::runtime_error& e) {
          ASSERT(std::string_view(e.what()) == "verbose_lifecycle_error");
          caught = true;
        }
      });
#endif

  while (executor.poll_one() > 0) {
  }

  ASSERT(done);
  ASSERT(result == 17);
#ifndef CORO_DISABLE_EXCEPTION
  ASSERT(caught);
#endif
  debug_coro_promise::dump();
  check_coro_leak();
  return 0;
}
