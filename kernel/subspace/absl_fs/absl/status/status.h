#pragma once

/*
 * Freestanding Status for DaveOS Phaser builds. Not Google Abseil —
 * enough surface for Phaser/toolbelt when linked without libabsl.
 */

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
};

class Status {
 public:
  Status() = default;

  Status(StatusCode code, std::string_view message)
      : code_(code), message_(message) {}

  [[nodiscard]] bool ok() const { return code_ == StatusCode::kOk; }
  [[nodiscard]] StatusCode code() const { return code_; }
  [[nodiscard]] std::string_view message() const { return message_; }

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
