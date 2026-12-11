#pragma once

#include <coroutine>
#include <cstddef>
#include <cstring>
#include <functional>
#include <new>
#include <type_traits>
#include <utility>

namespace coro {

// Lightweight move-only callable for executor scheduling.
// - Stores std::coroutine_handle<> directly without RTTI or heap allocation.
// - Stores small trivially copyable & trivially destructible callables inline (no heap allocation).
// - Stores larger or non-trivial callables on the heap so moving task_fn is always noexcept
//   and never invokes user move/copy constructors inside executor queue locks.
class task_fn {
 private:
  struct ops {
    void (*invoke)(void* storage);
    void (*destroy)(void* storage) noexcept;
  };

  static void invoke_coro(void* storage) {
    void* addr = nullptr;
    std::memcpy(&addr, storage, sizeof(addr));
    std::coroutine_handle<>::from_address(addr).resume();
  }

  static void destroy_noop(void*) noexcept {}

  static constexpr ops coro_ops{&invoke_coro, &destroy_noop};

  template <typename F>
  static constexpr bool is_inline_v =
      sizeof(F) <= sizeof(void*) && alignof(F) <= alignof(void*) && std::is_trivially_copyable_v<F> && std::is_trivially_destructible_v<F>;

  template <typename F>
  static void invoke_inline(void* storage) {
    (*std::launder(reinterpret_cast<F*>(storage)))();
  }

  template <typename F>
  static void invoke_heap(void* storage) {
    void* ptr = nullptr;
    std::memcpy(&ptr, storage, sizeof(ptr));
    (*static_cast<F*>(ptr))();
  }

  template <typename F>
  static void destroy_heap(void* storage) noexcept {
    void* ptr = nullptr;
    std::memcpy(&ptr, storage, sizeof(ptr));
    delete static_cast<F*>(ptr);
  }

  template <typename F>
  static constexpr ops inline_ops{&invoke_inline<F>, &destroy_noop};

  template <typename F>
  static constexpr ops heap_ops{&invoke_heap<F>, &destroy_heap<F>};

 public:
  constexpr task_fn() noexcept = default;
  constexpr task_fn(std::nullptr_t) noexcept {}

  task_fn(std::coroutine_handle<> handle) noexcept {
    if (handle) {
      void* addr = handle.address();
      std::memcpy(storage_, &addr, sizeof(addr));
      ops_ = &coro_ops;
    }
  }

  template <typename Promise>
  task_fn(std::coroutine_handle<Promise> handle) noexcept : task_fn(std::coroutine_handle<>(handle)) {}

  task_fn(std::function<void()> fn) {
    if (fn) {
      auto* ptr = new std::function<void()>(std::move(fn));
      std::memcpy(storage_, &ptr, sizeof(ptr));
      ops_ = &heap_ops<std::function<void()>>;
    }
  }

  template <typename Callable, typename Decayed = std::decay_t<Callable>>
    requires(!std::is_same_v<Decayed, task_fn> && !std::is_same_v<Decayed, std::nullptr_t> && !std::is_same_v<Decayed, std::function<void()>> &&
             !std::is_convertible_v<Decayed, std::coroutine_handle<>> && std::is_invocable_v<Decayed&>)
  task_fn(Callable&& fn) {
    if constexpr (std::is_pointer_v<Decayed> && std::is_function_v<std::remove_pointer_t<Decayed>>) {
      if (!fn) {
        return;
      }
    }
    if constexpr (is_inline_v<Decayed>) {
      ::new (static_cast<void*>(storage_)) Decayed(std::forward<Callable>(fn));
      ops_ = &inline_ops<Decayed>;
    } else {
      auto* ptr = new Decayed(std::forward<Callable>(fn));
      std::memcpy(storage_, &ptr, sizeof(ptr));
      ops_ = &heap_ops<Decayed>;
    }
  }

  ~task_fn() {
    if (ops_) {
      ops_->destroy(storage_);
    }
  }

  task_fn(const task_fn&) = delete;
  task_fn& operator=(const task_fn&) = delete;

  task_fn(task_fn&& other) noexcept : ops_(std::exchange(other.ops_, nullptr)) {
    std::memcpy(storage_, other.storage_, sizeof(storage_));
  }

  task_fn& operator=(task_fn&& other) noexcept {
    if (this != &other) {
      task_fn old(std::move(*this));
      ops_ = std::exchange(other.ops_, nullptr);
      std::memcpy(storage_, other.storage_, sizeof(storage_));
    }
    return *this;
  }

  task_fn& operator=(std::nullptr_t) noexcept {
    reset();
    return *this;
  }

  void reset() noexcept {
    if (ops_) {
      auto* old_ops = std::exchange(ops_, nullptr);
      old_ops->destroy(storage_);
    }
  }

  explicit operator bool() const noexcept {
    return ops_ != nullptr;
  }

  [[nodiscard]] bool is_coroutine() const noexcept {
    return ops_ == &coro_ops;
  }

  void operator()() {
    if (ops_) {
      ops_->invoke(storage_);
    }
  }

 private:
  const ops* ops_ = nullptr;
  alignas(void*) unsigned char storage_[sizeof(void*)]{};
};

}  // namespace coro
