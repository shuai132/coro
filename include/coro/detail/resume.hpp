#pragma once

#include <coroutine>
#include <exception>

#include "coro/executor.hpp"

namespace coro::detail {

// A trivial target lets built-in queues retain a continuation without owning a user callback.
struct resume_task {
  std::coroutine_handle<> handle_;

  void operator()() const {
    handle_.resume();
  }
};

// GCC 16 on macOS can unwind past an inlined noexcept boundary at -O2.
// Catch explicitly so a committed task can never look like a rejected launch.
inline void invoke_or_terminate(auto fn) noexcept {
#ifndef CORO_DISABLE_EXCEPTION
  try {
    fn();
  } catch (...) {
    std::terminate();
  }
#else
  fn();
#endif
}

// Only for irreversible handoffs. Submit once and let the executor decide
// whether to retry. Launches that can still unwind use the executor directly.
inline void resume_via(executor* exec, std::coroutine_handle<> handle) noexcept {
  if (exec) {
    invoke_or_terminate([&] {
      exec->dispatch(resume_task{handle});
    });
  } else {
    handle.resume();
  }
}

inline void post_resume_via(executor* exec, std::coroutine_handle<> handle) noexcept {
  if (exec) {
    invoke_or_terminate([&] {
      exec->post(resume_task{handle});
    });
  } else {
    handle.resume();
  }
}

}  // namespace coro::detail
