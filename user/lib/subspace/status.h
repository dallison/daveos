#pragma once

/*
 * Lightweight Status / StatusOr for the DaveOS Subspace C++ client.
 * absl is not available in the guest; this mirrors the StatusOr usage
 * pattern from upstream Subspace without pulling it in.
 */

#include <expected>
#include <string>
#include <utility>

namespace subspace {

class Status {
 public:
  Status() = default;
  explicit Status(std::string msg) : msg_(std::move(msg)) {}

  [[nodiscard]] static Status Ok() { return Status{}; }
  [[nodiscard]] static Status Error(std::string msg) {
    return Status(std::move(msg));
  }

  [[nodiscard]] bool ok() const { return msg_.empty(); }
  [[nodiscard]] explicit operator bool() const { return ok(); }
  [[nodiscard]] const std::string& message() const { return msg_; }
  [[nodiscard]] const char* ToString() const { return msg_.c_str(); }

 private:
  std::string msg_;
};

inline Status OkStatus() { return Status::Ok(); }

template <class T>
class StatusOr {
 public:
  StatusOr(T value) : result_(std::move(value)) {}
  StatusOr(Status status) : result_(std::unexpected(std::move(status))) {}
  StatusOr(std::unexpected<Status> u) : result_(std::move(u)) {}

  [[nodiscard]] bool ok() const { return result_.has_value(); }
  [[nodiscard]] explicit operator bool() const { return ok(); }

  [[nodiscard]] Status status() const {
    return ok() ? Status::Ok() : result_.error();
  }

  [[nodiscard]] T& value() & { return *result_; }
  [[nodiscard]] const T& value() const& { return *result_; }
  [[nodiscard]] T&& value() && { return std::move(*result_); }

  [[nodiscard]] T& operator*() & { return *result_; }
  [[nodiscard]] const T& operator*() const& { return *result_; }
  [[nodiscard]] T* operator->() { return &*result_; }
  [[nodiscard]] const T* operator->() const { return &*result_; }

 private:
  std::expected<T, Status> result_;
};

}  // namespace subspace
