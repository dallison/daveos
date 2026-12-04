// SPDX-License-Identifier: Apache-2.0
// Error reporting shared by every davedb layer.

#pragma once

#include <cerrno>
#include <cstring>
#include <expected>
#include <format>
#include <string>
#include <string_view>
#include <utility>

namespace davedb {

struct Error {
  std::string message;
};

template <class T>
using Result = std::expected<T, Error>;
using Status = Result<void>;

template <class... Args>
[[nodiscard]] std::unexpected<Error> fail(std::format_string<Args...> fmt,
                                          Args&&... args) {
  return std::unexpected(Error{std::format(fmt, std::forward<Args>(args)...)});
}

// "what: strerror(errno)".
[[nodiscard]] inline std::unexpected<Error> fail_errno(std::string_view what) {
  return std::unexpected(Error{std::format("{}: {}", what, strerror(errno))});
}

}  // namespace davedb
