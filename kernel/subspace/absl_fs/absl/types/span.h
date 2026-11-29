#pragma once

/*
 * Minimal Span for DaveOS Phaser builds.
 * Also pulls <vector> — real absl/types/span.h did so transitively, and
 * toolbelt/payload_buffer.h relies on that include.
 */

#include <cstddef>
#include <type_traits>
#include <vector>

namespace absl {

template <typename T>
class Span {
 public:
  using element_type = T;
  using value_type = std::remove_cv_t<T>;
  using pointer = T*;
  using const_pointer = const T*;
  using reference = T&;
  using const_reference = const T&;
  using size_type = size_t;

  Span() = default;
  Span(T* ptr, size_t len) : ptr_(ptr), len_(len) {}

  template <typename U, typename = std::enable_if_t<std::is_convertible_v<U*, T*>>>
  Span(U* ptr, size_t len) : ptr_(ptr), len_(len) {}

  template <typename U, typename = std::enable_if_t<std::is_convertible_v<U*, T*>>,
            typename = void>
  Span(const Span<U>& other) : ptr_(other.data()), len_(other.size()) {}

  template <typename C,
            typename = decltype(std::declval<C&>().data()),
            typename = decltype(std::declval<C&>().size())>
  Span(C& c) : ptr_(c.data()), len_(c.size()) {}

  [[nodiscard]] T* data() const { return ptr_; }
  [[nodiscard]] size_t size() const { return len_; }
  [[nodiscard]] bool empty() const { return len_ == 0; }

  [[nodiscard]] T* begin() const { return ptr_; }
  [[nodiscard]] T* end() const { return ptr_ + len_; }

  T& operator[](size_t i) const { return ptr_[i]; }

  [[nodiscard]] Span subspan(size_t pos,
                             size_t count = static_cast<size_t>(-1)) const {
    if (pos > len_) {
      pos = len_;
    }
    const size_t n = count > len_ - pos ? len_ - pos : count;
    return Span(ptr_ + pos, n);
  }

 private:
  T* ptr_ = nullptr;
  size_t len_ = 0;
};

template <typename T>
Span<T> MakeSpan(T* ptr, size_t len) {
  return Span<T>(ptr, len);
}

template <typename T, size_t N>
Span<T> MakeSpan(T (&arr)[N]) {
  return Span<T>(arr, N);
}

template <typename C>
auto MakeSpan(C& c) -> Span<std::remove_pointer_t<decltype(c.data())>> {
  return Span<std::remove_pointer_t<decltype(c.data())>>(c.data(), c.size());
}

template <typename T>
Span<const T> MakeConstSpan(const T* ptr, size_t len) {
  return Span<const T>(ptr, len);
}

template <typename T, size_t N>
Span<const T> MakeConstSpan(const T (&arr)[N]) {
  return Span<const T>(arr, N);
}

template <typename C>
auto MakeConstSpan(const C& c)
    -> Span<const std::remove_pointer_t<decltype(c.data())>> {
  using E = std::remove_pointer_t<decltype(c.data())>;
  return Span<const E>(c.data(), c.size());
}

}  // namespace absl
