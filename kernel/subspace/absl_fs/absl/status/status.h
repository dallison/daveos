#pragma once

/*
 * Freestanding Status for DaveOS Phaser builds. Not Google Abseil —
 * enough surface for Phaser/toolbelt when linked without libabsl.
 */

#include "absl/strings/string_view.h"

#include <ostream>
#include <sstream> /* Phaser DebugString; real Abseil pulled this in */
#include <string>
#include <string_view>
#include <utility>

namespace absl {

enum class StatusCode {
  kOk = 0,
  kInvalidArgument = 1,
  kResourceExhausted = 2,
  kInternal = 3,
  kFailedPrecondition = 4,
  kOutOfRange = 5,
  kNotFound = 6,
  kUnimplemented = 7,
  kAlreadyExists = 8,
};

class Status {
 public:
  Status() = default;

  Status(StatusCode code, std::string_view message)
      : code_(code), message_(message) {}

  [[nodiscard]] bool ok() const { return code_ == StatusCode::kOk; }
  [[nodiscard]] StatusCode code() const { return code_; }
  [[nodiscard]] std::string_view message() const { return message_; }
  [[nodiscard]] std::string ToString() const {
    if (ok()) {
      return "OK";
    }
    return message_.empty() ? "ERROR" : message_;
  }

 private:
  StatusCode code_ = StatusCode::kOk;
  std::string message_;
};

inline Status OkStatus() { return Status(); }

inline Status InvalidArgumentError(std::string_view msg) {
  return Status(StatusCode::kInvalidArgument, msg);
}

inline Status ResourceExhaustedError(std::string_view msg) {
  return Status(StatusCode::kResourceExhausted, msg);
}

inline Status InternalError(std::string_view msg) {
  return Status(StatusCode::kInternal, msg);
}

inline Status FailedPreconditionError(std::string_view msg) {
  return Status(StatusCode::kFailedPrecondition, msg);
}

inline Status OutOfRangeError(std::string_view msg) {
  return Status(StatusCode::kOutOfRange, msg);
}

inline Status NotFoundError(std::string_view msg) {
  return Status(StatusCode::kNotFound, msg);
}

inline Status UnimplementedError(std::string_view msg) {
  return Status(StatusCode::kUnimplemented, msg);
}

inline Status AlreadyExistsError(std::string_view msg) {
  return Status(StatusCode::kAlreadyExists, msg);
}

inline std::ostream& operator<<(std::ostream& os, const Status& status) {
  if (status.ok()) {
    return os << "OK";
  }
  if (!status.message().empty()) {
    return os << status.message();
  }
  return os << "ERROR";
}

}  // namespace absl
