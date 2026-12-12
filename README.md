# coro

[![CI](https://github.com/shuai132/coro/actions/workflows/ci.yml/badge.svg)](https://github.com/shuai132/coro/actions/workflows/ci.yml)
<img alt="feature" src="https://img.shields.io/badge/c++20-Coroutines-orange">
<img alt="language" src="https://img.shields.io/github/languages/top/shuai132/coro">

A lightweight C++20 coroutine library with async tasks, concurrency control, and synchronization primitives.

[中文文档](README_CN.md)

## Benchmark

**Fast coroutine execution, low allocation overhead, and a rich set of easy-to-use coroutine components.** In the current single-threaded benchmarks, with frame caching either enabled or disabled, coro stands out with faster coroutine calls and nested calls than both Asio and async_simple, while matching Asio in coroutine switching performance. It outperforms async_simple across all three workloads.

Apple M2 / Apple Clang 21 / Release. Median of 11 rounds with 1 million operations per round. Values are ns/op; lower is better.

| Frame cache | Workload | coro | async_simple | Asio | coro time reduction vs async_simple | coro time reduction vs Asio |
|---|---|---:|---:|---:|---:|---:|
| On | Coroutine call | **10.83** | 57.80 | 16.82 | **81.26%** | **35.61%** |
| On | 8-level nesting | **255.23** | 462.53 | 382.35 | **44.82%** | **33.25%** |
| On | Coroutine switch | **47.08** | 71.31 | 47.24 | **33.98%** | **0.34%** |
| Off | Coroutine call | **33.06** | 58.31 | 54.63 | **43.30%** | **39.48%** |
| Off | 8-level nesting | **262.00** | 455.13 | 360.16 | **42.43%** | **27.25%** |
| Off | Coroutine switch | 47.39 | 71.93 | **47.26** | **34.12%** | -0.28% |

Time reduction is calculated as `(reference library − coro) / reference library × 100%`; a negative value means coro takes longer.

The frame cache setting applies to both coro and Asio; coro defaults to off, and async_simple uses its default allocator without a frame cache. For 1 million posts, coro and Asio make **8 and 9 C++ allocations**, respectively, compared with 1,000,007 for async_simple. See [benchmark](benchmark/README.md) for full resource measurements, native executor comparisons, and reproduction steps.

Common components are also measured across 14 scenarios for instruction counts, simulated cache misses, branch prediction, and heap allocations, with reproducible scripts and JSON results. See [ARM64 Linux performance and resource measurements](benchmark/arm64.md).

Beyond async tasks, coro provides `when_all` / `when_any`, channels, mutexes, condition variables, semaphores, events, latches, wait groups, timers, and coroutine-local storage. RAII, callback-to-coroutine conversion, and Asio interoperability help compose asynchronous workflows through simple, consistent APIs. The library is header-only and supports builds without exceptions, from desktop and server applications to MCUs.

## Table of Contents

- [Benchmark](#benchmark)
- [Preface](#preface)
- [API Overview](#api-overview)
- [Features](#features)
- [Requirements](#requirements)
- [Installation](#installation)
- [Quick Start](#quick-start)
- [Minimal Runnable Examples](#minimal-runnable-examples)
- [Executors](#executors)
- [Thread Safety Contract](#thread-safety-contract)
- [Timer](#timer)
- [Concurrency Operations](#concurrency-operations)
- [Synchronization Primitives](#synchronization-primitives)
    - [mutex](#mutex)
    - [condition_variable](#condition_variable)
    - [semaphore](#semaphore)
    - [channel](#channel)
    - [wait_group](#wait_group)
    - [latch](#latch)
    - [event](#event)
- [Cooperative Stop and Cleanup](#cooperative-stop-and-cleanup)
- [Coroutine-Local Storage](#coroutine-local-storage)
- [Callback to Coroutine](#callback-to-coroutine)
- [ASIO Adaptor](#asio-adaptor)
- [MCU Deployment: coro and an RTOS](#mcu-deployment-coro-and-an-rtos)
- [Configuration Options](#configuration-options)
- [Building Tests](#building-tests)
- [Project Structure](#project-structure)

## Preface

This project was initially created for learning C++20 coroutines. During some free time on weekends, I decided to
improve it by adding necessary APIs and synchronization primitives, and it has now become very comprehensive.

### Design Goals:

* Clear process, simple and easy to understand (hopefully so)

  C++20's coroutine design is very obscure, with APIs mainly designed for library developers. For any coroutine library,
  to understand its design, one must first understand the process and behavior of coroutine APIs.
  Therefore, it may not really be simple and easy to understand, but relatively speaking, this library tries not to use
  obscure templates, concept constraints, type nesting, or switching jump behaviors.


* Multi-platform support

  Embedded platform support, even usable on MCUs, is one of the design goals! On some platforms without general-purpose
  OS, or even without RTOS, and even without exception support, many open-source libraries cannot be used.
  And the compiler requirements are relatively high; some complex features are not fully supported by some compilers,
  even if the GCC version appears to be high.


* Bug-free (especially memory and threading issues)

  I found that many open-source libraries have surprisingly simple unit tests, especially in multi-threading where
  testing is almost non-existent. They also lack automated testing for race conditions and memory leaks (based on
  Sanitize), and their quality relies too heavily on user feedback. Even with high prominence, the engineering quality
  is not good enough.

I have also learned about some well-known C++20 coroutine open-source libraries, such as:

* [https://github.com/alibaba/async_simple](https://github.com/alibaba/async_simple)
* [https://github.com/jbaldwin/libcoro](https://github.com/jbaldwin/libcoro)

### Why reinventing the wheel:

* First, the design goals are different, as mentioned above.


* Another major reason is the design trade-offs. I want to prioritize **ease of understand and use** in API design,
  feature design, and implementation.

  For example, `libcoro` supports `co_await tp->schedule()` and recommends it as the paradigm for thread switching,
  which I think is extremely inappropriate. Switching threads within the same code block context is very
  counter-intuitive and error-prone.

  For example, the synchronization primitive design in `async_simple` and `libcoro` requires users to call them in
  coroutine context, such as `co_await semaphore.release()`.
  I believe looser constraints are easier to use, allowing users to call `semaphore.release()` anywhere.

  There are many similar design trade-offs, not listing them one by one.


* They are somewhat cumbersome in the design of coroutine types and behaviors.

  For example, to detach a coroutine, one has to go through multiple layers of wrapping. This is not a major issue, but
  I think it's completely unnecessary. This would go through multiple coroutine creation-to-destruction lifecycles,
  making it difficult to troubleshoot issues.


* Summary

  These open-source libraries all have their unique designs. After later seeing the implementation of `async_simple`, I
  was surprised to find that many designs are very similar! But the details and trade-offs are different.

### Design Philosophy and Trade-offs

`coro` intentionally stays small, readable, and predictable rather than trying to be an all-in-one runtime:

- **Tasks and synchronization, not an OS I/O framework**: `coro` provides async tasks, combinators, and coroutine synchronization primitives. Built-in executors (`executor_loop`, `executor_poll`) focus on simple single-thread driving; for production networking or multi-core thread pools, plug in an external runtime such as Asio via `asio_executor` rather than duplicating `epoll`/`kqueue`/`io_uring` or a work-stealing pool.
- **Clarity and determinism over lock-free everything**: Wait queues are intrusive (avoiding per-wait heap allocations), and primitives use a `MUTEX` template parameter (`std::mutex` for `_mt`, `dummy_mutex` for `_st`) so single-threaded code pays zero lock overhead while multithreaded code remains straightforward to reason about and verify under TSan.
- **Explicit lifetime and cooperative stopping**: Rather than threading implicit cancellation hooks through every primitive and timer, `coro` favors structured task ownership via `async_scope` and explicit cooperative shutdown (`event`, `channel::close()`, `wait_group`).
- **Pay only for what you enable**: Optional capabilities such as `CORO_ENABLE_FRAME_CACHE`, `CORO_ENABLE_LOCAL_STORAGE`, `CORO_DEBUG_ASYNC_STACK`, `CORO_DISABLE_EXCEPTION`, and `CORO_SINGLE_THREAD` stay opt-in so default builds remain lean and portable, including `-fno-exceptions` environments.

## API Overview

| Name                                         | Description                                           |
|----------------------------------------------|-------------------------------------------------------|
| `coro::async<T>`                             | Async task type, supports `co_await` and `co_return`  |
| `coro::spawn(executor, awaitable)`           | Spawn a coroutine on an executor                      |
| `coro::spawn_local(awaitable)`               | Spawn a coroutine on the current executor             |
| `coro::when_all(awaitables...) -> awaitable` | Wait for all tasks to complete (variadic or `std::vector`) |
| `coro::when_any(awaitables...) -> awaitable` | Wait for any task to complete (variadic or `std::vector`)  |
| `coro::async_scope`                          | Structured scope that tracks spawned tasks until `join()`  |
| `coro::sleep(duration)`                      | Async wait for specified duration (chrono duration)   |
| `coro::delay(ms)`                            | Async wait for specified milliseconds                 |
| `co_await chrono_duration`                   | Async wait directly (e.g., `co_await 1s`)             |
| `coro::mutex`                                | Coroutine-safe mutex                                  |
| `coro::condition_variable`                   | Coroutine-safe condition variable for synchronization |
| `coro::event`                                | Event synchronization primitive                       |
| `coro::latch`                                | Countdown latch for synchronization                   |
| `coro::counting_semaphore`                   | Counting semaphore for resource control               |
| `coro::wait_group`                           | Wait group for coordinating multiple coroutines       |
| `coro::channel<T>`                           | Go-style channel for inter-coroutine communication    |
| `coro::executor`                             | Executor base class interface                         |
| `coro::executor_loop`                        | Event loop based executor                             |
| `coro::executor_poll`                        | Polling based executor                                |
| `coro::current_executor()`                   | Get current executor                                  |
| `coro::callback_awaiter<T>`                  | Convert callback-style APIs to coroutines             |
| `coro::coro_local<T>`                        | Coroutine-local storage (like thread_local)           |
| `coro::inherit_coro_local()`                 | Ensure local storage exists                           |

## Features

- 🚀 **Header-only**: No compilation required, just include and use
- 📦 **C++20 Standard**: Built on C++20 coroutine features
- 🔄 **Async Tasks (async/awaitable)**: Support `co_await` and `co_return`
- ⏰ **Timer Support**: Built-in `sleep` and `delay` async waiting
- 🔀 **Concurrency Primitives**: Support `when_all` and `when_any` operations
- 📨 **Channel**: Go-style channels with buffered and unbuffered modes
- 🔒 **Mutex**: Coroutine-safe mutex with RAII-style `scoped_lock`
- 🎛️ **Executors**: Polling mode (`executor_poll`), event loop mode (`executor_loop`), or custom implementation
- ⚠️ **Exception Support**: Optional exception handling, can be disabled via macro
- 🛠️ **Debug Support**: Built-in coroutine leak detection
- 🔍 **Unit Tests**: Comprehensive unit and integration tests
- 📦 **Embedded Support**: Compatible with MCU and embedded platforms
- 🧩 **Extended Synchronization Primitives**: Additional synchronization tools including condition variables, events,
  latches, semaphores, and wait groups
- 🗂️ **Coroutine-Local Storage**: Thread-local-like storage scoped to coroutines with inheritance support

## Requirements

- A compiler and standard library with working C++20 coroutine support (`<coroutine>` and `std::coroutine_handle`)
- CMake 3.15+ (optional, for building tests)

GCC builds need tail-call elimination for bounded stack usage across repeated immediate `co_await` operations.
The CMake `coro` target enables `-foptimize-sibling-calls` for GCC consumers, including Debug builds; add it manually
when using the headers directly. This option also enables tail-call optimization in the consuming target's other C++
functions and can change debugger backtraces. Verify stack usage on your target ABI and toolchain.

GCC 10 also requires `-fcoroutines`; the CMake `coro` target supplies this option automatically.

GCC 10.3 does not pass the coroutine regression suite: some lvalue awaiters fail to compile, and temporary aggregate awaiters can release shared ownership prematurely. Use a toolchain that passes the test suite; C++20 mode alone is insufficient to establish compatibility.

On bare-metal standard libraries without `std::mutex`, include individual component headers (for example,
`coro/channel.hpp`) and use `_st` aliases or supply an explicit mutex template argument. Native-mutex defaults and
`_mt` aliases are unavailable on these toolchains. Provide a platform executor and define `CORO_DISABLE_EXCEPTION`
when compiling without exceptions. The umbrella `coro.hpp`, bundled executors, and promise leak tracing
require standard threading support. `when_*` can use a threadless standard library with `CORO_SINGLE_THREAD` enabled.

The CMake target links detected native thread support when `std::mutex` is available and link probes are enabled.
Threadless component builds keep no native thread dependency. For direct header use or compile-only cross toolchains,
provide any required platform thread flags yourself, such as `-pthread` on older Linux runtimes.

## Installation

### Option 1: Direct Include

As a header-only library, simply add the `include` directory to your project's include path:

```cpp
#include "coro.hpp"
```

### Option 2: CMake

```cmake
add_subdirectory(coro)
target_link_libraries(your_target coro)
```

## Quick Start

### Basic Usage

`async<T>` supports both expressions and braced initialization in `co_return`, including move-only aggregate results.

A completed task can be awaited again without restarting its body. Non-void results are moved out on each successful
await, so later awaits observe their moved-from state; retain the extracted result when it is needed again. Stored
exceptions are rethrown on each await. A task supports one active awaiter at a time and must remain alive and unmoved during that await.
Dropping an unstarted task releases its frame. Dropping a started, unfinished task detaches it rather than cancelling it;
its referenced data and executor must remain alive until completion. Manual coroutine-handle resumes follow the same rules.
Launching an already completed task with `detach()` or `spawn()` releases its frame without restarting its body.

```cpp
#include <iostream>
#include "coro/coro.hpp"
#include "coro/time.hpp"
#include "coro/executor_loop.hpp"

using namespace coro;

// Define an async task returning int
async<int> fetch_data() {
    co_await sleep(100ms);  // Async wait for 100 milliseconds
    co_return 42;
}

// Define a void async task
async<void> process() {
    int data = co_await fetch_data();
    std::cout << "Data: " << data << std::endl;
}

int main() {
    executor_loop executor;

    // Launch the task and stop the event loop when it finishes
    process().detach(executor, [&executor] {
        executor.stop();
    });
    
    // Run event loop
    executor.run_loop();
    return 0;
}

// Using spawn_local inside coroutine
async<void> main_task() {
    co_await spawn_local(process());
}
```

### Launch Coroutine with Callback

`detach(executor)` launches a detached task; `detach(executor, on_success)` and, with exceptions enabled,
`detach(executor, on_success, on_error)` also support result and exception callbacks. All overloads consume the task and return `void`.
The success callback receives no arguments for a `void` task, or the moved result otherwise. The error callback receives exceptions
thrown by the task or its success callback. With exceptions enabled, the callback overloads ignore these exceptions if no error callback
is supplied. Callbacks may run before `detach()` returns when the executor dispatches inline.

`with_callback(...)` still returns a lazy `async<void>` that can subsequently be awaited or detached.

```cpp
async<int> compute() {
    co_await sleep(50ms);
    co_return 123;
}

// Handle result with callback
compute().detach(
    executor,
    [](int result) {
        std::cout << "Result: " << result << std::endl;
    },
    [](std::exception_ptr ex) {
        // Optional exception handling
        try {
            std::rethrow_exception(ex);
        } catch (const std::exception& e) {
            std::cerr << "Error: " << e.what() << std::endl;
        }
    }
);
```

### Get Current Executor

```cpp
async<void> example() {
    executor* exec = co_await current_executor();
    // Use exec...
}
```

Call `bind_executor(exec)` before starting the task. When directly awaiting a child bound to another executor, the child runs on its selected executor and the caller continues on its own executor. Unbound children inherit their caller's executor.
These direct cross-executor awaits queue both child starts and caller continuations, avoiding recursive dispatch when the executors share a thread.

## Minimal Runnable Examples

Each file demonstrates basic component usage with a complete `main()` and no test utilities. Start with [task.cpp](examples/task.cpp).

| File | Usage |
|------|-------|
| [task.cpp](examples/task.cpp) | Create a task, await a result, inherit the executor |
| [mutex.cpp](examples/mutex.cpp) | RAII locking and contention |
| [channel.cpp](examples/channel.cpp) | Send, receive, and close |
| [broadcast.cpp](examples/broadcast.cpp) | Broadcast to waiting receivers with a polling executor |
| [semaphore.cpp](examples/semaphore.cpp) | Limit concurrent work |
| [condition_variable.cpp](examples/condition_variable.cpp) | Wait for a predicate under a lock and notify |
| [wait_group.cpp](examples/wait_group.cpp) | Register tasks and wait for completion |
| [latch.cpp](examples/latch.cpp) | One-shot rendezvous |
| [event.cpp](examples/event.cpp) | Wait for and set a signal |
| [when.cpp](examples/when.cpp) | Wait for all tasks or the first completion |
| [timer.cpp](examples/timer.cpp) | Asynchronous delay |
| [callback.cpp](examples/callback.cpp) | Adapt an asynchronous callback to co_await |
| [coro_local.cpp](examples/coro_local.cpp) | Set and inherit coroutine-local values |

```bash
cmake -S . -B build -DCORO_BUILD_TEST=OFF -DCORO_BUILD_EXAMPLES=ON
cmake --build build --config Debug -j
ctest --test-dir build -C Debug -L examples --output-on-failure

# Run one example (Windows/MSVC: build/Debug/coro_example_task.exe)
./build/coro_example_task
```

Examples default to ON when built as the main project and OFF when included as a subproject, just like tests. Override with `-DCORO_BUILD_EXAMPLES=ON/OFF`. Add `-DCORO_DISABLE_EXCEPTION=ON` for a no-exceptions build. Examples use one executor thread; synchronization primitives can also use their `_st` variants. `coro_local.cpp` enables local storage itself. CI builds and runs every example across the existing desktop Debug/Release, exception, and sanitizer matrix.

## Executors

The built-in `executor_loop` and `executor_poll` share the `executor_base` implementation. They primarily target conventional OS environments and rely on standard-library thread synchronization, clocks, and dynamic memory support.
For bare-metal or resource-constrained MCUs, implement a [custom executor](#custom-executor) through `coro::executor` to connect task scheduling and timers to the platform's own facilities.

The built-in executors and `asio_executor` saturate unrepresentable `post_delayed_ns()` deadlines at the steady clock's maximum time point.

The built-in executors service both ready timers and posted tasks, so a continuously replenished queue cannot starve the other.
User callback targets are moved and destroyed outside queue locks, allowing captured resources to post work during cleanup.
General queued callbacks reuse up to two empty `std::function<void()>` objects per thread, allocating on a miss and releasing the cache at thread exit.
Captured resources are released immediately; this cache is independent of the optional frame cache. Large captures and queue growth may still allocate. With RTTI enabled, built-in coroutine continuations store just their handle; inline `dispatch()` calls also avoid this allocation.
With RTTI enabled, `detach()` on the driving thread of an exact `executor_poll` or `executor_loop` starts the task
without allocating a shared owner for the start callback. Queued starts, subclasses and custom executors keep
the owning callback so that discarding the last copy releases an unstarted task.

### executor_loop

Condition variable based event loop, suitable for main thread:

```cpp
#include "coro/executor_loop.hpp"

executor_loop executor;

// Launch coroutines...

// Block until stop() is called
executor.run_loop();
```

`executor_loop` inherits from `executor_poll` and adds condition-variable waiting when no task is ready.

| Entry point | Behavior | Return value |
|-------------|----------|--------------|
| `poll_one()` | Execute at most one ready task without waiting | `0` or `1` |
| `run_loop()` | Keep executing tasks and waiting until stopped | `void` |

No work guard is needed to keep an idle executor running.
`run_loop()` waits for new tasks or timer deadlines when the queue is empty, and keeps waiting between tasks until `stop()`.
Calls after stopping return immediately. Empty callbacks are skipped. Ordinary callback exceptions propagate to the caller
without stopping the executor.

Call all driving entry points only from the same fixed thread; multiple runner threads are not supported.
The first driving call binds the executor to that thread. Afterwards, `dispatch()` runs inline on that thread,
including between calls, after a driving call returns or throws, and after `stop()`. Other threads and calls before binding use `post()`.

`stop()` wakes an idle loop and prevents further dequeues without waiting for queued timers to expire.
A task already dequeued may finish; pending callbacks remain owned by the executor until its destruction.
Subsequent `post()` and `post_delayed_ns()` calls discard new tasks and release their callbacks, including queued coroutine resumptions.
Finish required work before calling `stop()`.

### executor_poll

Non-blocking polling mode, suitable for integration with existing event loops:

```cpp
#include "coro/executor_poll.hpp"

executor_poll executor;

// Launch coroutines...

// Call in your main loop
while (!executor.stopped()) {
    executor.poll_one();
    // Other work...
    std::this_thread::sleep_for(10ms);
}
```

Each `executor_poll::poll_one()` executes at most one ready task and must always be called from the same fixed thread.
After polling starts, `dispatch()` runs inline on that thread, including between polls and after `stop()`; calls before the first poll or from other threads go through `post()`.
After `stop()`, polling stops dequeuing tasks, and `post()` and `post_delayed_ns()` discard new tasks and release their callbacks.

`poll_one()` returns `std::size_t`: `1` after invoking one ready task, or `0` when no task is ready or the executor has stopped.
It skips empty callbacks and does not wait for new tasks or timers to expire. A return value of `0` does not mean all coroutines
have completed; future timers may still be pending. The count covers tasks dequeued and invoked by this call, including a coroutine
resumption; callbacks invoked inline within that task are not counted separately. Exceptions from ordinary callbacks propagate to
the caller. `poll_one()` does not bound the execution time of an individual task.

### Custom Executor

Inherit from `coro::executor` interface to implement custom executors:

```cpp
struct my_executor : coro::executor {
    void dispatch(std::function<void()> fn) override;      // Execute immediately or later
    void post(std::function<void()> fn) override;          // Execute later
    void post_delayed_ns(std::function<void()> fn, uint64_t delay_ns) override;  // Delayed execution
};
```

`coro::executor` only defines scheduling operations. `stop()` belongs to concrete event-loop types such as
`executor_loop` and `executor_poll`; stop an external event loop through its owning context.
`executor_base` shares the built-in executors' queue implementation and has a `protected` constructor; derived classes provide `dispatch()` and task-driving entry points.
`dispatch()` may invoke a callback before returning and reenter its caller. Use `post()` to queue work, although another execution thread may still run the callback before `post()` returns.

If `post()` throws, the executor must neither run nor retain the callback. Built-in executors call
`notify_waiters(false)` under the queue lock after insertion. Overrides must not throw. An exception
escaping this notification terminates the process because the queue already owns the task.

Once a waiter has been removed or a completion published, coro cannot roll back the handoff.
It calls the bound executor's `post()` or `dispatch()` once. If that call throws, coro terminates.
Any retry belongs inside the executor. This does not change how task launches report errors or how
`stop()` discards work without throwing.

## Thread Safety Contract

Prefer one fixed thread per executor, with external threads submitting work, balancing performance and ease of reasoning.
Both `executor_loop` and `executor_poll` require one fixed driving thread; external threads may submit work or call `stop()`.
Use `_mt` primitives across threads; keep all `_st` operations and notifications on one thread. Do not concurrently operate on the same task or awaiter.

Children inherit the parent's executor unless explicitly bound; bound coroutines resume through their executors, while immediately ready operations continue inline.
`stop()` does not cancel or complete coroutines: both built-in executors stop dequeuing tasks and timers.
Pending callbacks are released when the executor is destroyed; destroying queued coroutine handles does not destroy their coroutine frames.
After stopping, new timers and queued coroutine resumptions are rejected regardless of the calling thread.
Wait for coroutines and external callbacks to finish before stopping executors, joining threads, and destroying related objects.

### Choosing Default Names, `_mt`, and `_st`

For primitives with these variants, the default name and `_mt` use the same thread-safe implementation; `_st`
requires single-threaded use. For example:

| Name | Actual type | Intended use |
|------|-------------|--------------|
| `wait_group` | `wait_group_t<std::mutex>` | General-purpose default, protecting internal state with a mutex |
| `wait_group_mt` | `wait_group_t<std::mutex>` | Exactly the same type as the default, explicitly expressing cross-thread use |
| `wait_group_st` | `wait_group_t<dummy_mutex>` | No internal mutex locking; the caller keeps all operations and notifications on one thread |

`event`, `latch`, `condition_variable`, `counting_semaphore`, and `binary_semaphore` follow the same convention.
When the standard library supports `std::mutex`, `channel<T>` also defaults to `std::mutex` and is the same type as
`channel_mt<T>`; `channel_st<T>` uses `dummy_mutex`. `coro::mutex` is a separate implementation based on atomics
and does not provide `mutex_mt` / `mutex_st` aliases.

Selection guidelines:

- Prefer the default name for general-purpose code or when the calling threads are uncertain. Use `_mt` to make
  intentional cross-thread sharing explicit.
- Choose `_st` explicitly when every operation stays on one thread, such as an event loop run by one fixed thread,
  to avoid internal mutex overhead. The default version also works on one thread; `_st` does not imply that all
  atomic operations, allocations, or other overhead disappear.
- Consider the calling thread of every operation, including `done()`, `set()`, queries, and notifications, not just
  the thread running the waiting coroutine. A worker thread directly calling `done()` requires the default or `_mt`
  version even if only one thread waits. Alternatively, external threads can use a thread-safe submission API to
  post operations to the thread owning an `_st` primitive.
- Thread safety protects the primitive's internal state, not application data. It does not permit concurrent
  operations on the same task / awaiter or destruction while an object is still in use.
- When the standard library does not provide `std::mutex`, the corresponding default aliases, `_mt`
  aliases, and default template arguments are unavailable. Include component headers and use `_st`, or explicitly
  supply a platform-appropriate mutex type. Default names do not silently switch to single-threaded versions.

## Timer

```cpp
#include "coro/time.hpp"

async<void> timer_example() {
    // Using chrono duration
    co_await sleep(100ms);
    co_await sleep(std::chrono::seconds(1));
    
    // Or using milliseconds
    co_await delay(500);  // 500 milliseconds
}
```

`sleep(duration)` and direct `co_await duration` submit non-positive durations to the executor as zero-delay operations.
`sleep(duration)` and `delay(ms)` saturate positive values that exceed the nanosecond representation at `std::chrono::nanoseconds::max()`.

## Concurrency Operations

When bound to an executor, nonempty `when_all()` and `when_any()` queue their initial child launch and the resumption
of suspended callers. This keeps deeply nested combinations from growing the native call stack.

### when_all

Wait for all tasks to complete:

With exceptions enabled, `when_all()` waits for all launched children before rethrowing the first recorded error.
If launching a child fails, subsequent children are not started.

```cpp
#include "coro/when.hpp"

async<int> task1() { co_await sleep(100ms); co_return 1; }
async<int> task2() { co_await sleep(50ms);  co_return 2; }
async<void> task3() { co_await sleep(75ms); }

async<void> example() {
    // Wait for all tasks, returns tuple of non-void results
    auto [r1, r2] = co_await when_all(task1(), task2(), task3());
    // r1 = 1, r2 = 2
    // task3 is void type, not included in result
    
    // If all tasks are void type
    co_await when_all(task3(), task3());
    
    // If only one non-void task, returns value directly (not tuple)
    int result = co_await when_all(task3(), task1(), task3());
    // result = 1

    // Dynamic number of homogeneous tasks via std::vector
    std::vector<async<int>> batch;
    batch.push_back(task1());
    batch.push_back(task2());
    std::vector<int> values = co_await when_all(std::move(batch));
    // values = {1, 2}
}
```

### when_any

Wait for any task to complete:

```cpp
async<void> example() {
    // Returns first completed task
    auto result = co_await when_any(task1(), task2(), task3());
    
    // result.index indicates completed task index
    std::cout << "Task " << result.index << " completed first" << std::endl;
    
    // Get completed task's return value (if not void)
    if (result.index == 0) {
        int value = result.template get<0>();
    } else if (result.index == 1) {
        int value = result.template get<1>();
    }
    // index == 2's task3 is void type
}
```

`when_any()` requires at least one awaitable. Starting it with an empty vector throws `std::invalid_argument`
at the await point or calls `std::terminate()` with `CORO_DISABLE_EXCEPTION`.
For nonempty input, `when_any()` returns when the first task completes and does not cancel the remaining tasks.
Slower tasks continue running on their executors.
A `std::vector<async<T>>` overload is also provided, returning `std::pair<size_t, T>` (or `size_t` for `void`).
To stop remaining tasks and safely release shared resources, see [Cooperative Stop and Cleanup](docs/cooperative-stop.md).

### async_scope

Track dynamically spawned tasks within a structured scope and await their completion before leaving the scope:

```cpp
#include "coro/async_scope.hpp"

async<void> example() {
    coro::async_scope scope;
    int total = 0;

    for (int i = 1; i <= 4; ++i) {
        co_await scope.spawn_local([](int& acc, int v) -> async<void> {
            co_await sleep(10ms);
            acc += v;
        }(total, i));
    }

    // Waits for all spawned tasks to finish (and rethrows the first exception if exceptions are enabled)
    co_await scope.join();
}
```

Use `async_scope_mt` (default `async_scope`) across threads and `async_scope_st` on a single thread. Every spawned task must be joined via `co_await scope.join()` before the scope is destroyed.

## Mutex

Coroutine-safe mutex:

### Using scoped_lock (Recommended)

```cpp
#include "coro/mutex.hpp"

coro::mutex mtx;

async<void> critical_section() {
    {
        auto guard = co_await mtx.scoped_lock();
        // Critical section code
        // ...
    }  // Auto unlock
}
```

### Manual lock/unlock

```cpp
async<void> manual_lock() {
    co_await mtx.lock();
    // Critical section code
    mtx.unlock();
}
```

### Early Unlock

```cpp
async<void> early_unlock() {
    auto guard = co_await mtx.scoped_lock();
    // Critical section code...
    
    guard.unlock();  // Manual early unlock

    // Non-critical section code...
}
```

## Synchronization Primitives

The library provides several coroutine-safe synchronization primitives:

### mutex

Coroutine-safe mutex:

#### Using scoped_lock (Recommended)

```cpp
#include "coro/mutex.hpp"

coro::mutex mtx;

async<void> critical_section() {
    {
        auto guard = co_await mtx.scoped_lock();
        // Critical section code
        // ...
    }  // Auto unlock
}
```

The mutex must be unlocked before it is destroyed, and waiting coroutines must remain alive until they are resumed.

#### Manual lock/unlock

```cpp
async<void> manual_lock() {
    co_await mtx.lock();
    // Critical section code
    mtx.unlock();
}
```

#### Early Unlock

```cpp
async<void> early_unlock() {
    auto guard = co_await mtx.scoped_lock();
    // Critical section code...

    guard.unlock();  // Manual early unlock

    // Non-critical section code...
}
```

### condition_variable

Coroutine-safe condition variable, similar to Go's `sync.Cond`. Must be used with `coro::mutex`.

```cpp
#include "coro/condition_variable.hpp"
#include "coro/mutex.hpp"

coro::condition_variable cv;
coro::mutex mtx;
bool ready = false;

async<void> waiter() {
    auto guard = co_await mtx.scoped_lock();
    while (!ready) {
        // Wait releases the held mutex and suspends the coroutine
        co_await cv.wait(mtx);
        // Re-acquire the lock before checking the condition again
        co_await mtx.lock();
    }

    // Or replace the loop with the predicate version, while holding the lock:
    // co_await cv.wait(mtx, [&]{ return ready; });
}

async<void> notifier() {
    {
        auto guard = co_await mtx.scoped_lock();
        ready = true;
    }
    // Wake up one waiting coroutine
    cv.notify_one();
    // Or wake up all waiting coroutines
    // cv.notify_all();
}
```

Waiters must stay alive until they are notified. Notifications that race with the waiter's unlock path are handled, but
the non-predicate `wait()` still returns without re-acquiring the user mutex. Notifications cannot resume a waiter until
its internal queue locking and user mutex unlocking have returned.

### semaphore

A counting semaphore for controlling access to a shared resource with a limited number of permits.

```cpp
#include "coro/semaphore.hpp"

async<void> example() {
    // Create a semaphore with 3 permits
    coro::counting_semaphore sem(3);

    // Acquire a permit (suspends if not available)
    co_await sem.acquire();

    // Or acquire multiple permits
    // co_await sem.acquire(2);

    // Release a permit
    sem.release();

    // Or release multiple permits
    // sem.release(2);

    // Try to acquire without blocking
    if (sem.try_acquire()) {
        // Successfully acquired
        sem.release(); // Don't forget to release
    }

    // Check available permits
    int available = sem.available();

    // For binary semaphore (mutex-like behavior)
    // coro::binary_semaphore binary_sem(1);
}
```

A release cannot resume an acquiring coroutine until its waiter registration has finished unlocking the internal queue.

`counting_semaphore(initial, max)` requires `0 <= initial <= max`. `acquire(n)` and `release(n)` require `n > 0`, and
`release(n)` must not raise the available permits above `max`. When coroutines are queued, permits are granted to the
front waiter first.

### channel

Go-style channel implementation for inter-coroutine communication:

Waiting senders and receivers bound to an executor resume through its queue, including when the channel closes.
This keeps channel pipelines from growing the native call stack. Unbound waiters resume inline.

`channel_st<T>` is intended for single-threaded use. The channel and its awaiters must be used and destroyed on the same thread.

#### Unbuffered Channel

```cpp
#include "coro/channel.hpp"
#include "coro/when.hpp"

async<void> producer(channel<int>& ch) {
    co_await ch.send(42);  // Blocks until receiver is ready
    co_await ch.send(100);
    ch.close();
}

async<void> consumer(channel<int>& ch) {
    while (true) {
        auto val = co_await ch.recv();
        if (!val.has_value()) {
            // Channel is closed
            break;
        }
        std::cout << "Received: " << *val << std::endl;
    }
}

async<void> example() {
    channel<int> ch;  // Unbuffered channel

    // Keep the channel alive until both tasks finish.
    co_await when_all(producer(ch), consumer(ch));
}
```

#### Buffered Channel

```cpp
async<void> example() {
    channel<int> ch(10);  // Buffer size of 10

    // Send doesn't block when buffer is not full
    co_await ch.send(1);
    co_await ch.send(2);

    // Check status
    bool empty = ch.empty();
    bool full = ch.full();
    size_t size = ch.size();
    size_t capacity = ch.capacity();
}
```

#### Channel Broadcast

The library also supports broadcast functionality, which sends a value to ALL waiting receivers simultaneously:

```cpp
#include <iostream>
#include "coro/channel.hpp"
#include "coro/executor_poll.hpp"

using namespace coro;

async<void> receive_once(channel<int>& ch, int id) {
    if (auto value = co_await ch.recv()) {
        std::cout << "Receiver " << id << " got: " << *value << std::endl;
    }
}

async<void> broadcast_once(channel<int>& ch) {
    size_t notified = co_await ch.broadcast(42);
    std::cout << "Broadcast notified " << notified << " receivers" << std::endl;
}

int main() {
    executor_poll exec;
    channel<int> ch;
    int finished = 0;
    auto on_finished = [&finished] {
        ++finished;
    };

    for (int id = 1; id <= 3; ++id) {
        receive_once(ch, id).detach(exec, on_finished);
        exec.poll_one();  // Ensure this receiver reaches recv() before broadcasting.
    }

    broadcast_once(ch).detach(exec, on_finished);
    while (finished != 4) {
        exec.poll_one();  // Keep the channel alive until all four tasks finish.
    }
    return 0;
}
```

Broadcast differs from regular send in that:

- `send()` sends to only one receiver (or blocks if no receiver is available)
- `broadcast()` sends to ALL currently waiting receivers simultaneously
- `broadcast()` returns the number of receivers that were notified
- If no receivers are waiting, `broadcast()` completes immediately without buffering

If copying a broadcast value throws, all receivers remain queued and no value is delivered; the caller can retry or close the channel.

### wait_group

A wait group, similar to Go's `sync.WaitGroup`, for coordinating multiple coroutines.

```cpp
#include "coro/wait_group.hpp"

async<void> worker_task(coro::wait_group& wg, std::string name, int work_ms) {
    // Do some work
    co_await sleep(work_ms * 1ms);
    std::cout << name << " completed\n";

    // Signal completion
    wg.done();  // or wg.add(-1);
}

async<void> example() {
    coro::wait_group wg;

    // Add 2 operations to wait for
    wg.add(2);

    // Launch worker coroutines
    spawn(executor, worker_task(wg, "Worker1", 100));
    spawn(executor, worker_task(wg, "Worker2", 150));

    // Wait for all operations to complete
    co_await wg.wait();
    // Or use direct co_await: co_await wg;

    // Check current count
    int count = wg.get_count();
}
```

The counter must never become negative. Destroying a wait group with outstanding work or waiters is invalid.

### latch

A countdown latch that allows coroutines to wait until a set number of operations complete.

```cpp
#include "coro/latch.hpp"

async<void> example() {
    // Create a latch with count 3
    coro::latch latch(3);

    // In some other coroutines, count down:
    // latch.count_down(); // Called 3 times by different coroutines

    // Wait for the latch to reach zero
    co_await latch.wait();
    // Or use direct co_await: co_await latch;

    // Alternative: count down and wait in one operation
    // co_await latch.arrive_and_wait();

    // Check current count
    int current_count = latch.get_count();
}
```

The initial count must be non-negative, and `count_down(n)` must not reduce the count below zero.

### event

An event synchronization primitive that allows one or more coroutines to wait until the event is set.

```cpp
#include "coro/event.hpp"

coro::event evt;

async<void> waiter() {
    // Wait for the event to be set
    co_await evt.wait();
    // Or use direct co_await: co_await evt;
}

async<void> setter() {
    // Set the event, waking up all waiters
    evt.set();

    // Clear the event (future waits will block until set() is called again)
    // evt.clear();

    // Check if the event is set (non-blocking)
    bool is_set = evt.is_set();
    co_return;
}
```

`event` is a manual-reset event: `set()` and `clear()` are idempotent state changes. `set()` releases all current waiters
and lets future waiters pass until `clear()` is called.
For suspended waiters associated with an executor, `set()` queues their continuation on that executor. A waiter without an executor resumes directly on the calling thread.

## Cooperative Stop and Cleanup

Use an `event` to broadcast a stop request and a `wait_group` to wait for tasks to finish cleanup.
After `when_any` returns, remaining branches still run and must be explicitly notified and joined.

See [Cooperative Stop and Cleanup](docs/cooperative-stop.md) for the complete example, exception handling, and lifetime rules.

## Coroutine-Local Storage

Coroutine-local storage provides thread-local-like storage scoped to coroutines. Each `coro_local<T>` instance acts as a
unique key for storing values, similar to `thread_local` but for coroutines.

### Basic Usage

Enable `CORO_ENABLE_LOCAL_STORAGE` before including any coro header, consistently across all translation units.
With CMake, configure `-DCORO_ENABLE_LOCAL_STORAGE=ON` and link the `coro` target to propagate this definition.

Keys are identified by address. Keep a key alive at a stable address while the current coroutine or its descendants may use its entries.
Destroying the key does not erase values, and constructing a new key at that address can find the old entries.
For shorter key lifetimes, erase the relevant entries or finish all their users before reusing the address.
`erase()` only removes the current coroutine's local entry; inherited entries can remain. Global or static keys usually provide the required lifetime.

```cpp
#ifndef CORO_ENABLE_LOCAL_STORAGE
#define CORO_ENABLE_LOCAL_STORAGE
#endif
#include <iostream>
#include <string>
#include "coro/coro_local.hpp"

// Define a storage key (like thread_local, typically static)
static coro::coro_local<int> request_id;
static coro::coro_local<std::string> user_name;

coro::async<void> process_request() {
    // Set value for current coroutine
    co_await request_id.set(42);
    co_await user_name.set("Alice");

    // Get value (returns default-constructed T if not set)
    int id = co_await request_id.get();
    std::string name = co_await user_name.get();

    std::cout << "Processing request " << id << " for " << name << std::endl;
}
```

### API Reference

```cpp
coro::coro_local<T> storage;

// Set value for current coroutine
co_await storage.set(value);

// Get value (returns default T{} if not set)
T value = co_await storage.get();

// Get as optional (returns std::nullopt if not set)
std::optional<T> opt = co_await storage.get_optional();

// Get a borrowed pointer (may point into an ancestor; nullptr if not set)
T* ptr = co_await storage.get_ptr();

// Check if value exists
bool exists = co_await storage.has();

// Erase the local override (an inherited value becomes visible again)
co_await storage.erase();
```

### Inheritance from Parent Coroutine

Directly awaited child coroutines automatically inherit access to parent values. Calling `set()` creates or replaces a local
value without changing the parent. Detached tasks start with independent storage.
`inherit_coro_local()` only ensures the current coroutine has a storage map; it is optional for inheritance and local writes.
Read-only children share inherited storage without allocating an empty map. The first `set()`, or an explicit
`inherit_coro_local()`, creates a local override layer; `erase()` never removes an ancestor's value.
Inherited storage remains alive until the child's local values have been destroyed, even if the parent task is released first.
Releasing a retained child also releases exclusively owned ancestor storage iteratively, without recursion proportional to inheritance depth.

```cpp
static coro::coro_local<int> context_id;

async<void> parent_coro() {
    co_await context_id.set(100);

    // Child coroutine can read parent's value
    auto child = []() -> async<void> {
        int id = co_await context_id.get();
        std::cout << "Child sees: " << id << std::endl;  // Prints: 100
        co_return;
    };

    co_await child();
}
```

### Local Overrides

Use `set()` to override an inherited value in the child. `erase()` removes only that local override, exposing the inherited
value again. `get_ptr()` returns a borrowed pointer to the stored value, which may belong to an ancestor; modifying through
that pointer changes the ancestor's value. To keep a modification local, read with `get()` and write back with `set()`:

```cpp
async<void> parent_coro() {
    co_await context_id.set(100);

    auto child = []() -> async<void> {
        // Read parent's value
        int id = co_await context_id.get();  // 100

        // Modify locally (doesn't affect parent)
        co_await context_id.set(200);

        id = co_await context_id.get();  // 200
        co_return;
    };

    co_await child();

    // Parent's value is unchanged
    int id = co_await context_id.get();  // Still 100
}
```

### Isolation Between Concurrent Coroutines

Each coroutine has its own isolated storage. Concurrent coroutines do not interfere with each other:

```cpp
async<void> concurrent_example() {
    static coro::coro_local<int> task_id;

    auto task_a = []() -> async<void> {
        co_await task_id.set(111);
        co_await coro::sleep(50ms);
        int id = co_await task_id.get();  // Still 111
        co_return;
    };

    auto task_b = []() -> async<void> {
        co_await task_id.set(222);
        co_await coro::sleep(50ms);
        int id = co_await task_id.get();  // Still 222
        co_return;
    };

    // Both tasks run concurrently with isolated storage
    co_await coro::spawn_local(task_a());
    co_await coro::spawn_local(task_b());
}
```

## Callback to Coroutine

Use `callback_awaiter` to convert callback-style APIs to coroutines:

The awaiting coroutine must have a bound or inherited executor. The two overloads differ in whether the registration function receives that executor.

With exceptions enabled, failures while storing or extracting the callback result are rethrown at `co_await`.

```cpp
// Registration without an executor parameter
async<int> async_operation() {
    int result = co_await callback_awaiter<int>([](auto callback) {
        // Async operation, call callback when done
        std::thread([callback = std::move(callback)]() {
            std::this_thread::sleep_for(100ms);
            callback(42);  // Return result
        }).detach();
    });
    co_return result;
}

// Registration with an executor parameter
async<void> async_void_operation() {
    co_await callback_awaiter<void>([](executor* exec, auto callback) {
        // Can use executor for scheduling
        exec->post_delayed_ns(std::move(callback), 1000000);  // Execute after 1ms
    });
}
```

## ASIO Adaptor

Use `asio_executor` to run coro tasks on Asio, and `await_asio()` / `await_coro()` to call between coroutine types.
Asio supplies I/O and underlying scheduling, coro supplies tasks and synchronization components, and the application
manages contexts and resource lifetimes. The adapter is optional and grows with concrete needs, without rewrapping I/O
or building a general compatibility framework.

Both bridges support move-only results without requiring default construction or assignment.

### asio_executor

`asio_executor` accepts `io_context&` or an executor convertible to `asio::any_io_executor`, including
`socket.get_executor()`, strands, and `thread_pool` executors. `get_asio_executor()` returns the stored executor.

```cpp
#include "coro/adaptor/asio_adaptor.hpp"

asio::io_context io_ctx;
asio::ip::tcp::socket socket(asio::make_strand(io_ctx));
coro::asio_executor exec(socket.get_executor());

spawn(exec, my_coro_task());
io_ctx.run();
```

Use `spawn(exec, task)` or call `task.bind_executor(exec)` before task start to select the executor; explicit bindings take precedence.
Unbound child tasks inherit their parent's executor. Strand affinity is preserved across suspension and nested
bridge calls. A strand serializes execution without fixing a thread; tasks can still interleave at suspension points.

- Keep the adapter at the same address and its context alive until all tasks and callbacks finish. Do not move from or
  reassign the adapter during that time; destroying it does not cancel tasks.
- The adapter has no `stop()`. The caller's `io_ctx.stop()` stops the whole context without cancelling I/O or draining
  tasks. For graceful shutdown, cancel I/O and wait for tasks and callbacks to finish before destroying resources.
- If tasks await external callbacks with no outstanding Asio work, keep `run()` alive as needed with
  `asio::make_work_guard(io_ctx)`.

### await_asio

`await_asio()` allows coro coroutines to `co_await` ASIO awaitables. The awaiting coro task must be bound to or inherit an
`asio_executor`:

```cpp
#include "coro/adaptor/asio_adaptor.hpp"

// ASIO coroutine
asio::awaitable<int> asio_fetch_data() {
    auto executor = co_await asio::this_coro::executor;
    asio::steady_timer timer(executor);
    timer.expires_after(100ms);
    co_await timer.async_wait(asio::use_awaitable);
    co_return 42;
}

// coro coroutine calling ASIO coroutine
coro::async<void> coro_task() {
    // Use await_asio to call ASIO awaitable from coro
    int result = co_await coro::await_asio(asio_fetch_data());
    std::cout << "Got: " << result << std::endl;
    
    // Also works with void return type
    co_await coro::await_asio(some_asio_void_task());
}
```

### await_coro

`await_coro()` allows ASIO coroutines to `co_await` coro asyncs. Unbound coro tasks inherit the ASIO coroutine's
executor, including its strand. `asio::thread_pool` is also supported:

If cancellation takes effect, the wait reports `asio::error::operation_aborted`; an already determined result is
unaffected by later cancellation. Cancelling the wait does not stop the coro task, so keep its referenced data alive
until it finishes.

```cpp
#include "coro/adaptor/asio_adaptor.hpp"

// coro coroutine
coro::async<int> coro_compute() {
    co_await coro::sleep(100ms);
    co_return 99;
}

// ASIO coroutine calling coro coroutine
asio::awaitable<void> asio_task() {
    // Use await_coro to call coro async from ASIO
    int result = co_await coro::await_coro(coro_compute());
    std::cout << "Got: " << result << std::endl;
    
    // Also works with void return type
    co_await coro::await_coro(some_coro_void_task());
}
```

### Nested Calls

You can have deeply nested cross-framework calls:

```cpp
// coro -> asio -> coro
coro::async<int> coro_task() {
    // Call ASIO coroutine which internally calls coro coroutine
    int result = co_await coro::await_asio(asio_intermediate());
    co_return result;
}

asio::awaitable<int> asio_intermediate() {
    // Call coro coroutine from within ASIO
    int value = co_await coro::await_coro(another_coro_task());
    co_return value * 2;
}

// asio -> coro -> asio  
asio::awaitable<int> asio_task() {
    int result = co_await coro::await_coro(coro_intermediate());
    co_return result;
}

coro::async<int> coro_intermediate() {
    int value = co_await coro::await_asio(another_asio_task());
    co_return value + 1;
}
```

### Exception Handling

Exceptions propagate correctly across framework boundaries:

```cpp
// Exception from ASIO caught in coro
coro::async<void> coro_catches_asio_exception() {
    try {
        co_await coro::await_asio(asio_throws());
    } catch (const std::exception& e) {
        std::cout << "Caught: " << e.what() << std::endl;
    }
}

// Exception from coro caught in ASIO
asio::awaitable<void> asio_catches_coro_exception() {
    try {
        co_await coro::await_coro(coro_throws());
    } catch (const std::exception& e) {
        std::cout << "Caught: " << e.what() << std::endl;
    }
}
```

### Complete Example

```cpp
#include <chrono>
#include <iostream>
#include "coro/coro.hpp"
#include "coro/time.hpp"
#include "coro/adaptor/asio_adaptor.hpp"

using namespace coro;

asio::awaitable<void> asio_sleep(std::chrono::milliseconds duration) {
    auto executor = co_await asio::this_coro::executor;
    asio::steady_timer timer(executor);
    timer.expires_after(duration);
    co_await timer.async_wait(asio::use_awaitable);
}

asio::awaitable<int> asio_compute() {
    co_return 42;
}

async<void> main_task() {
    // Mix coro and ASIO coroutines freely
    co_await sleep(50ms);  // coro timer
    co_await await_asio(asio_sleep(50ms));  // ASIO timer
    
    int result = co_await await_asio(asio_compute());
    std::cout << "Result: " << result << std::endl;
}

int main() {
    asio::io_context io_ctx;
    asio_executor exec(io_ctx);
    
    spawn(exec, main_task());
    
    io_ctx.run();
    return 0;
}
```

## MCU Deployment: coro and an RTOS

For MCU applications dominated by peripheral interaction and I/O waits, **coro combined with interrupts is often
a lightweight, straightforward first choice**. Interrupts respond promptly to hardware events, while coro organizes
multiple workflows in the main loop. This provides convenient concurrency while reducing RTOS task management
and the memory reserved for a separate task stack per workflow.

More precisely, coro excels at **complex workflows with many waits that do not each need an independent preemption
priority**, such as sensor acquisition, serial communication, device initialization, and communication retries.
An RTOS such as FreeRTOS is a better fit when task priorities, preemptive scheduling, or an existing RTOS ecosystem
are needed. Both have strengths: projects already using an RTOS can also use coro to make asynchronous workflows
within tasks easier to follow.

### Where coro Helps

- **Clear workflows:** Use `co_await` to express asynchronous steps in order, retaining local variables and RAII while reducing callbacks and manual state machines.
- **Flexible memory use:** Multiple coroutines share an execution context without reserving separate task stacks. Include frames, queues, and the execution stack in the budget; see [memory deployment guidance](#coroutine-frame-memory-and-mcu-deployment).
- **Easy composition and integration:** Compose workflows with `async<T>`, `when_all`, and other primitives; connect existing drivers through executors and callback adaptation. The library is header-only and supports disabling exceptions.

### Choosing and Combining Them

- **Bare metal with mostly I/O waits:** Consider coro + interrupts first, with the main loop driving the executor.
- **Task-level preemption and priorities:** Use an RTOS; coro itself does not provide preemptive scheduling.
- **Real-time control alongside complex workflows:** Use high-priority RTOS tasks for control and another task hosting a coro executor for concurrent communication, acquisition, and similar workflows.

Keep interrupt handlers limited to necessary data capture and notification, and resume coroutines in the main loop
or RTOS task context; `_mt` does not imply ISR safety. Lengthy computation or blocking calls on one serial executor
delay other coroutines, so bound continuous execution time.

The library currently has no built-in FreeRTOS adaptor. Implement `coro::executor` for the platform, integrating
event queues, clocks, and wakeups. Built-in executors depend on standard-library threading, mutexes, and related
facilities; for bare-metal deployment, verify toolchain support or use a platform executor.

## Configuration Options

Define configuration and debug macros before including any coro header, with the same definitions in every translation unit that uses the library. Prefer a shared configuration header or target-wide build definitions. Mixing settings such as `CORO_DISABLE_EXCEPTION` can change promise layouts and violates the one-definition rule, even if a debug build appears to work.

### Single-Thread Coroutine State

Define `CORO_SINGLE_THREAD` when all coroutine-owned state is accessed, copied, and destroyed on one executor thread:

```cpp
#define CORO_SINGLE_THREAD
#include "coro/coro.hpp"
#include "coro/when.hpp"
```

The default is off. CMake users can enable it with `-DCORO_SINGLE_THREAD=ON`; the `coro` target exports the macro.
Internal `when_*` and coroutine-local storage ownership uses `shared_ptr_st` through one shared-state alias and factory.
Combiners also use a dummy mutex and plain completion counters and flags. The internal `detail::atomic<T>` alias selects
`atomic_st<T>` in this mode and `std::atomic<T>` otherwise, keeping one access interface without a runtime mode check.
Explicit `_mt` / `_st` primitives retain their threading contracts; executor state and external callback handoffs remain atomic.

Other threads may post work through a thread-safe executor, but must not directly access the coroutine-owned state.
Launch callbacks in `detach()` and the Asio adapter retain standard shared ownership across their submission boundaries.
Bare-metal applications supply a platform executor; interrupts only enqueue data or notifications through an ISR-safe path,
while the main loop creates and operates on coroutines.
The macro does not make arbitrary `post()` implementations or synchronization primitives ISR-safe.

The default test build includes `single_thread` CTest targets alongside the normal suite.
With the CMake option enabled globally, the test suite includes only these single-thread targets; examples retain their normal build option:

```bash
ctest --test-dir build -L single_thread --output-on-failure
```

### Disable Exceptions

Define `CORO_DISABLE_EXCEPTION` macro to disable exception support and reduce overhead:

```cpp
#define CORO_DISABLE_EXCEPTION
#include "coro/coro.hpp"
```

Or via CMake:

```cmake
add_definitions(-DCORO_DISABLE_EXCEPTION)
```

Defining `CORO_DISABLE_EXCEPTION` removes all explicit library `try`/`catch` blocks, exception storage, rethrowing,
and exception-dependent cleanup and rollback, even when the compiler still enables exceptions. The coroutine-required
`unhandled_exception()` hook remains as a fail-fast `std::terminate()` path; it does not capture, store, or propagate errors.

In this mode, `detach()` and `with_callback()` do not provide overloads accepting an error callback; success callbacks remain available.

In this mode, logging hooks, user value operations, mutex operations, and executor callbacks used by the library must not
throw. The library does not catch diagnostic failures or recover from failed creation, broadcast copies, or waiter unlocks.
An exception escaping a coroutine body, disabled-mode promise construction, initial suspension, or another `noexcept`
operation terminates the program.

The macro does not change compiler flags or control exception handling inside the standard library or ASIO. With compiler
exceptions enabled, coroutine lowering can still generate implicit exception handling. For a platform that requires a
fully exception-disabled build, also disable compiler exceptions, for example with GCC/Clang:

```bash
c++ -std=c++20 -fno-exceptions -DCORO_DISABLE_EXCEPTION -Iinclude main.cpp
```

The CMake option `-DCORO_DISABLE_EXCEPTION=ON` exports the macro to consumers; this project's test builds also disable
compiler exceptions. Consumers are responsible for their own compiler and third-party exception settings.

If the CMake option is not set, configuration probes the compiler's current exception mode and defaults the option to
`ON` when exceptions are unavailable, or `OFF` otherwise. An explicit cache option or parent-project variable always takes
precedence, including `OFF`; an incompatible explicit choice can therefore fail to compile. CMake caches the selected value.
To detect again after changing compiler flags, configure with `-UCORO_DISABLE_EXCEPTION`. The probe uses toolchain/global
CMake compiler flags; for exception flags set through directory or target compile options, set this option explicitly.
Keep all translation units configured consistently.

### Coroutine Frame Memory and MCU Deployment

Coroutine frames use global `operator new/delete` by default, so applications can reuse their
existing allocator without changing `async<T>` usage.

`CORO_ENABLE_FRAME_CACHE` (default OFF) enables per-thread reuse of exact-size frames.
Configure the positive compile-time values
`CORO_FRAME_CACHE_SLOTS` (default 2) and `CORO_FRAME_CACHE_MAX_BYTES` (default 512)
through CMake or preprocessor definitions. Retained frame memory is bounded by their product,
plus TLS bookkeeping; capacity is not preallocated. Large and over-aligned frames use the global allocator.
The cache needs thread-local storage, adds no per-frame metadata, and releases retained memory at
thread exit. A frame destroyed on another thread can use that thread's already initialized cache. Allocation
also remains valid during later TLS destruction. Keep these macros consistent across translation units;
leave it disabled when immediate reclamation or an application-managed pool is preferred.

An RTOS task's required stack upper bound also needs analysis and runtime validation; headroom
reserved separately for each task may remain idle. Allocating and reclaiming coroutine frames
through a shared allocator lets successive tasks reuse storage, potentially improving limited
RAM utilization while supporting nested calls and temporary concurrency. Peak usage, allocation
latency, and exhaustion behavior still need to be planned for.

- **MCU deployments also need runtime allocation support**, but not necessarily a system heap:
  an existing application pool backed by static RAM can provide it.
- **Budget for simultaneously live frames.** The compiler determines each frame's size; parent,
  child, and internal helper frames can coexist. Bounded concurrency and nesting allow a preset
  budget, validated by measurements on the target; `sizeof(async<T>)` is not the frame size.
  Coroutine execution still needs a thread call stack, which must also be included in the budget.
- **Dynamic allocation does not necessarily cause uncontrolled fragmentation.** Fixed-block pools
  avoid external fragmentation within a pool, but still have internal waste and can run out of
  blocks. Variable-size allocators cannot universally guarantee zero fragmentation. Choose a
  strategy for the workload and leave headroom.
- **Disabling exceptions does not disable allocation.** `CORO_DISABLE_EXCEPTION` does not turn
  exhaustion into an empty task. With compiler exceptions disabled, the platform or allocator
  must define failure behavior such as termination or reset; the ordinarily throwing
  `operator new` must not simply return null.

Executor queues, channels, combinator shared state, and some debug facilities may also allocate.
Assess the entire call chain's memory requirements for MCU deployment and keep the allocator
alive until all related objects have been destroyed.

### Debug Coroutine Leaks

Logging hooks run on the calling thread and may be invoked concurrently; use a thread-safe logger. Leak counts are snapshots taken when each event is recorded.

`CORO_DEBUG_LIFECYCLE` and `CORO_DEBUG_LEAK_LOG` hooks must not throw in any configuration, including during coroutine
creation, destruction, and explicit dumps. Logging implementations must handle their own failures; the library provides
no propagation, suppression, or recovery guarantees for logging exceptions.

Operations that allocate, submit work to an executor, construct user values, or acquire a potentially throwing mutex are not generally
`noexcept`. Locking readiness/query operations use the mutex's exception specification, preserving nonthrowing `_st` variants.
Final suspension and destructors must remain nonthrowing: failure to deliver a continuation there is unrecoverable, and user value
destructors and internal mutex `unlock()` operations must not throw. A compatible condition-variable user mutex whose `unlock()` can fail is
handled separately when exception handling is enabled: its waiter is removed, or an in-flight notification completes before
the exception is rethrown at `co_await`.

The debug tracker retains its shared registry until process exit so static constructors and destructors can safely create coroutines.

Leak tracking preserves aligned allocations requested by the compiler. Clang builds with over-aligned coroutine state may require `-fcoro-aligned-allocation`.

```cpp
#define CORO_DEBUG_PROMISE_LEAK
#define CORO_DEBUG_LEAK_LOG printf  // Or other log function
#include "coro/coro.hpp"

// Check at program end
debug_coro_promise::dump();
```

### Debug Coroutine Lifecycle

```cpp
#define CORO_DEBUG_LIFECYCLE printf  // Or other log function
#include "coro/coro.hpp"
```

### Async Stacks in GDB / LLDB

Enable optional metadata when building your application (off by default):

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DCORO_DEBUG_ASYNC_STACK=ON
cmake --build build -j
```

For builds outside CMake, define `CORO_DEBUG_ASYNC_STACK` before including any coro headers
and compile with debug information (`-g`, or `/Zi` on MSVC). Use the **same macro setting in
all translation units**: this option changes the promise layout. CMake propagates it through
the `coro` interface target. It does not require `CORO_DEBUG_PROMISE_LEAK`.

Use a debugger with Python 3 scripting enabled. Load the script, stop the process, then list
frames and select an ID or frame address:

```text
(gdb) source tools/debugger/coro_debug.py
(gdb) coro-list
(gdb) coro-bt id:4
(gdb) coro-bt 0x12345678

(lldb) command script import tools/debugger/coro_debug.py
(lldb) coro-list
(lldb) coro-bt id:4
```

Example output (addresses and IDs vary):

```text
#0 id:4 frame=0x12345678 [live] async<int> debug_leaf() at test/coro_debug.cpp:28
#1 id:3 frame=0x12345000 [live] async<int> debug_middle() at test/coro_debug.cpp:33
#2 id:2 frame=0x12344000 [live] async<void> debug_root(int &) at test/coro_debug.cpp:37
```

The script follows `co_await` relationships, including internal `when_all` / `when_any`
wrappers, across thread switches. Each promise has an intrusive diagnostic record with a
unique lifetime ID. Records are removed when the frame is destroyed; reused addresses cannot
silently become different parents. A `when_any` loser can outlive its parent: the script reports
that the parent is no longer live. Ordinary `spawn` / `detach` tasks start independent chains;
there is no implicit link to the code that launched them. External promises end the chain
with an explicit metadata-unavailable message.

These are **logical async stacks**, complementary to native `bt`. Locations identify coroutine
functions, not the current instruction or every suspension point. `[live]` means the frame has
not reached final suspend; it does not distinguish running, suspended, and not yet started.
`[completed]` frames remain listed until destroyed, with their parent link cleared.
When the standard library lacks `std::source_location`, or with GCC before version 14,
compiler builtins collect source locations instead. Function names in this configuration
omit the full type signature.

Both commands read memory without calling functions in the debugged process, acquiring its
locks, or assuming a compiler's coroutine frame ABI. Stop **all threads** before using them.
They also work with a core containing the registry, frame metadata, and referenced strings,
plus matching debug symbols. LLDB can read omitted source strings from the matching binary
when a compact core leaves out read-only image pages. Image string reads are limited to 4096 bytes;
longer strings are shown with a trailing `...`. A regular Breakpad minidump may omit
the required frame memory; this is not a
Breakpad stackwalker extension. Interrupted registry updates, corrupt links, missing memory,
and traversal limits are reported rather than followed indefinitely (4096 records, 256 frames).

When enabled, metadata adds per-promise storage and a global mutex acquisition for registration,
parent changes, completion, and destruction; it performs no extra heap allocation per record.
When disabled, neither the record nor its synchronization is compiled in. Optimized builds
still need matching debug information; validate your compiler/debugger combination before
relying on it for production dumps.

To run the regression fixture and debugger checks:

```bash
./build/coro_debug
python3 test/debugger_test.py
python3 test/debugger_smoke.py gdb build/coro_debug
python3 test/debugger_smoke.py lldb build/coro_debug --core
```

## Building Tests

```bash
mkdir build && cd build
cmake ..
make

# Run tests
./coro_task
./coro_mutex
./coro_channel
./coro_when
./coro_condition_variable
./coro_event
./coro_latch
./coro_semaphore
./coro_wait_group
```

To enable the ASIO adaptor test, configure with the `ASIO_PATH` environment variable pointing to the
include directory containing `asio.hpp`. The build directory remembers this path for subsequent
reconfiguration. Set `ASIO_PATH` to a new path when configuring to change it, or explicitly set it to
an empty value to disable the ASIO test. Disabling exceptions still selects the placeholder test.

### WebAssembly

CI uses Emscripten 4.0.23 and Node.js to run the 13 examples and the core move-only regression,
including exception propagation and promise leak checks, in Debug/Release with exceptions on/off.
This covers single-threaded WebAssembly execution; browser integration and WebAssembly pthreads are not tested.
After activating the Emscripten SDK, run:

```bash
emcmake cmake -S test/cmake/wasm -B build_wasm -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_FLAGS=-fexceptions -DCORO_DISABLE_EXCEPTION=OFF
cmake --build build_wasm -j 2
ctest --test-dir build_wasm --output-on-failure
```

For the no-exception configuration, use `-DCMAKE_CXX_FLAGS=-fno-exceptions -DCORO_DISABLE_EXCEPTION=ON` in a separate build directory.

### CMake Options

| Option                         | Default              | Description               |
|--------------------------------|----------------------|---------------------------|
| `CORO_BUILD_TEST`              | ON (as main project) | Build tests               |
| `CORO_BUILD_EXAMPLES` | ON (as main project) | Build standalone usage examples |
| `CORO_BUILD_BENCHMARKS` | OFF | Build optional coroutine and resource comparisons |
| `CORO_BUILD_MICROBENCH` | OFF | Build standalone zero-dependency microbenchmarks |
| `CORO_ENABLE_FRAME_CACHE` | OFF | Enable per-thread coroutine frame caching |
| `CORO_FRAME_CACHE_SLOTS` | 2 | Maximum cached frames per thread (positive integer) |
| `CORO_FRAME_CACHE_MAX_BYTES` | 512 | Maximum cacheable frame size in bytes (positive integer) |
| `CORO_WARNINGS_AS_ERRORS`      | ON (tests or examples) | Treat project build warnings as errors |
| `CORO_ENABLE_SANITIZE_ADDRESS` | OFF                  | Enable AddressSanitizer   |
| `CORO_ENABLE_SANITIZE_THREAD`  | OFF                  | Enable ThreadSanitizer    |
| `CORO_DISABLE_EXCEPTION`       | Detected if unset    | Disable exception support |
| `CORO_SINGLE_THREAD`           | OFF                  | Confine coroutine-owned state to one executor thread |
| `CORO_DEBUG_ASYNC_STACK`       | OFF                  | Enable async debugger metadata |

Library headers, project tests, and CMake consumer regressions must build without compiler warnings across the CI matrix.
Warnings-as-errors are not exported through the library's interface to downstream consumers; consumer regression projects
enable them locally. ASIO headers are external
system includes. GCC TSan's documented inability to instrument ASIO's `atomic_thread_fence` calls is handled with
`-Wno-tsan` on the ASIO test target only; the fences and sanitizer instrumentation remain enabled.
The GCC 15 MinGW ASIO test disables inlining to avoid its coroutine-frame cleanup diagnostic while retaining
use-after-free warnings. These test settings do not affect library consumers.

## Project Structure

```
coro/
├── examples/                 # Minimal runnable examples
├── include/
│   ├── coro.hpp              # Main header (includes all components)
│   └── coro/
│       ├── coro.hpp          # Core coroutine implementation
│       ├── executor.hpp      # Executor interface
│       ├── executor_base.hpp  # Basic task executor
│       ├── executor_poll.hpp # Polling executor
│       ├── executor_loop.hpp # Event loop executor
│       ├── time.hpp          # Timer
│       ├── channel.hpp       # Channel
│       ├── condition_variable.hpp # Condition variable
│       ├── event.hpp         # Event synchronization primitive
│       ├── latch.hpp         # Latch
│       ├── mutex.hpp         # Mutex
│       ├── semaphore.hpp     # Semaphore
│       ├── wait_group.hpp    # Wait group
│       ├── when.hpp          # when_all/when_any
│       └── adaptor/
│           └── asio_adaptor.hpp  # ASIO interoperability adaptor
└── test/                     # Test files
```
