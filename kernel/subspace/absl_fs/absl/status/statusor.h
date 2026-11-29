#pragma once

#include "absl/status/status.h"

#include <cstdlib>
#include <new>
#include <type_traits>
#include <utility>

namespace absl {

template <typename T>
class StatusOr {
 public:
  StatusOr() : status_(InternalError("default StatusOr")), has_(false) {}

  StatusOr(const Status& status) : status_(status), has_(false) {
    if (status_.ok()) {
      status_ = InternalError("StatusOr constructed from OkStatus");
    }
  }

  StatusOr(Status&& status) : status_(std::move(status)), has_(false) {
    if (status_.ok()) {
      status_ = InternalError("StatusOr constructed from OkStatus");
    }
  }

  StatusOr(const T& value) : status_(OkStatus()), has_(true) {
    new (&storage_) T(value);
  }

  StatusOr(T&& value) : status_(OkStatus()), has_(true) {
    new (&storage_) T(std::move(value));
  }

  StatusOr(const StatusOr& other) : status_(other.status_), has_(other.has_) {
    if (has_) {
      new (&storage_) T(*other);
    }
  }

  StatusOr(StatusOr&& other) noexcept(
      std::is_nothrow_move_constructible_v<T>)
      : status_(std::move(other.status_)), has_(other.has_) {
    if (has_) {
      new (&storage_) T(std::move(*other));
      other.destroy();
      other.has_ = false;
      other.status_ = InternalError("moved-from StatusOr");
    }
  }

  ~StatusOr() { destroy(); }

  StatusOr& operator=(const StatusOr& other) {
    if (this == &other) {
      return *this;
    }
    destroy();
    status_ = other.status_;
    has_ = other.has_;
    if (has_) {
      new (&storage_) T(*other);
    }
    return *this;
  }

  StatusOr& operator=(StatusOr&& other) noexcept(
      std::is_nothrow_move_constructible_v<T> &&
      std::is_nothrow_move_assignable_v<T>) {
    if (this == &other) {
      return *this;
    }
    destroy();
    status_ = std::move(other.status_);
    has_ = other.has_;
    if (has_) {
      new (&storage_) T(std::move(*other));
      other.destroy();
      other.has_ = false;
      other.status_ = InternalError("moved-from StatusOr");
    }
    return *this;
  }

  StatusOr& operator=(const Status& status) {
    destroy();
    has_ = false;
    status_ = status;
    if (status_.ok()) {
      status_ = InternalError("StatusOr assigned OkStatus");
    }
    return *this;
  }

  StatusOr& operator=(const T& value) {
    destroy();
    status_ = OkStatus();
    has_ = true;
    new (&storage_) T(value);
    return *this;
  }

  StatusOr& operator=(T&& value) {
    destroy();
    status_ = OkStatus();
    has_ = true;
    new (&storage_) T(std::move(value));
    return *this;
  }

  [[nodiscard]] bool ok() const { return has_; }
  [[nodiscard]] const Status& status() const { return status_; }

  [[nodiscard]] T& value() & {
    ensure();
    return *ptr();
  }
  [[nodiscard]] const T& value() const& {
    ensure();
    return *ptr();
  }
  [[nodiscard]] T&& value() && {
    ensure();
    return std::move(*ptr());
  }

  T& operator*() & { return value(); }
  const T& operator*() const& { return value(); }
  T&& operator*() && { return std::move(value()); }

  T* operator->() { return &value(); }
  const T* operator->() const { return &value(); }

 private:
  void destroy() {
    if (has_) {
      ptr()->~T();
      has_ = false;
    }
  }

  void ensure() const {
    if (!has_) {
      std::abort();
    }
  }

  T* ptr() { return reinterpret_cast<T*>(&storage_); }
  const T* ptr() const { return reinterpret_cast<const T*>(&storage_); }

  Status status_;
  bool has_ = false;
  alignas(T) unsigned char storage_[sizeof(T)];
};

}  // namespace absl
