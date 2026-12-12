#pragma once

// This header defines non-inline global operator new/delete replacements.
// Include it in only one translation unit per test executable.

#include <cstddef>
#include <cstdlib>
#include <new>

#include "noinline.hpp"

namespace test_alloc_hook {

struct state {
  bool count_enabled = false;
  std::size_t count = 0;
  std::size_t* bytes = nullptr;
#ifndef CORO_DISABLE_EXCEPTION
  bool fail_enabled = false;
  int skip_before_fail = 0;
  std::size_t fail_match_size = 0;  // 0 matches any allocation size.
#endif
};

inline thread_local state current{};

// Keep each scope on one thread, including across any coroutine suspension.
struct scoped_guard {
  state previous_ = current;

  scoped_guard() noexcept {
    current = {};
  }
  scoped_guard(const scoped_guard&) = delete;
  scoped_guard& operator=(const scoped_guard&) = delete;

  ~scoped_guard() noexcept {
    current = previous_;
  }
};

}  // namespace test_alloc_hook

CORO_TEST_NOINLINE void* operator new(std::size_t size) {
  auto& hook = test_alloc_hook::current;
#ifndef CORO_DISABLE_EXCEPTION
  if (hook.fail_enabled && (hook.fail_match_size == 0 || hook.fail_match_size == size)) {
    if (hook.skip_before_fail == 0) {
      hook.fail_enabled = false;
      hook.fail_match_size = 0;
      throw std::bad_alloc();
    }
    --hook.skip_before_fail;
  }
#endif
  if (hook.count_enabled) {
    ++hook.count;
  }
  if (auto* memory = std::malloc(size ? size : 1)) {
    if (hook.bytes) {
      *hook.bytes += size;
    }
    return memory;
  }
#ifndef CORO_DISABLE_EXCEPTION
  throw std::bad_alloc();
#else
  std::abort();
#endif
}

CORO_TEST_NOINLINE void operator delete(void* memory) noexcept {
  std::free(memory);
}

CORO_TEST_NOINLINE void operator delete(void* memory, std::size_t) noexcept {
  std::free(memory);
}
