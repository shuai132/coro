#pragma once

#include <cassert>
#include <cstddef>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <utility>

namespace coro::detail {

template <typename T>
inline T* allocate_ring_storage(std::size_t count) {
  if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
#ifndef CORO_DISABLE_EXCEPTION
    throw std::bad_array_new_length();
#else
    std::terminate();
#endif
  }
  if constexpr (alignof(T) > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
    return static_cast<T*>(::operator new(sizeof(T) * count, std::align_val_t{alignof(T)}));
  } else {
    return static_cast<T*>(::operator new(sizeof(T) * count));
  }
}

template <typename T>
inline void deallocate_ring_storage(T* ptr) noexcept {
  if (!ptr) {
    return;
  }
  if constexpr (alignof(T) > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
    ::operator delete(ptr, std::align_val_t{alignof(T)});
  } else {
    ::operator delete(ptr);
  }
}

// Fixed-capacity circular buffer with single contiguous allocation and no runtime chunk allocations.
template <typename T>
class fixed_ring_buffer {
 public:
  explicit fixed_ring_buffer(std::size_t capacity) : capacity_(capacity) {
    if (capacity_ > 0) {
      data_ = allocate_ring_storage<T>(capacity_);
    }
  }

  ~fixed_ring_buffer() {
    clear();
    deallocate_ring_storage(data_);
  }

  fixed_ring_buffer(const fixed_ring_buffer&) = delete;
  fixed_ring_buffer(fixed_ring_buffer&&) = delete;
  fixed_ring_buffer& operator=(const fixed_ring_buffer&) = delete;
  fixed_ring_buffer& operator=(fixed_ring_buffer&&) = delete;

  [[nodiscard]] bool empty() const noexcept {
    return size_ == 0;
  }

  [[nodiscard]] std::size_t size() const noexcept {
    return size_;
  }

  [[nodiscard]] std::size_t capacity() const noexcept {
    return capacity_;
  }

  T& front() noexcept {
    assert(size_ > 0);
    return data_[head_];
  }

  template <typename... Args>
  void emplace(Args&&... args) {
    assert(size_ < capacity_);
    std::size_t tail = head_ + size_;
    if (tail >= capacity_) {
      tail -= capacity_;
    }
    std::construct_at(data_ + tail, std::forward<Args>(args)...);
    ++size_;
  }

  void push(T&& value) {
    emplace(std::move(value));
  }

  void push(const T& value) {
    emplace(value);
  }

  void pop() noexcept {
    assert(size_ > 0);
    std::destroy_at(data_ + head_);
    if (++head_ == capacity_) {
      head_ = 0;
    }
    --size_;
  }

 private:
  void clear() noexcept {
    while (size_ > 0) {
      pop();
    }
  }

  T* data_ = nullptr;
  std::size_t capacity_ = 0;
  std::size_t head_ = 0;
  std::size_t size_ = 0;
};

}  // namespace coro::detail
