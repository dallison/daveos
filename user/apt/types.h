// SPDX-License-Identifier: Apache-2.0
// Shared apt types, paths, and error results.

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace apt {

struct Error {
  std::string message;
};

template <class T>
using Result = std::expected<T, Error>;

using Status = Result<void>;

[[nodiscard]] inline Error fail(std::string message) {
  return Error{std::move(message)};
}

inline constexpr std::string_view kArch = "arm64";
inline constexpr std::string_view kLists = "/var/lib/apt/lists";
inline constexpr std::string_view kArchives = "/var/cache/apt/archives";
inline constexpr std::string_view kStatus = "/var/lib/dpkg/status";
inline constexpr std::string_view kSources = "/etc/apt/sources.list";
inline constexpr int kMaxRedirects = 5;
inline constexpr int kMaxRangeHops = 4096;
inline constexpr size_t kRangeChunk = 512 * 1024;
inline constexpr size_t kReadBuf = 8192;

struct Source {
  std::string uri;
  std::string suite;
  std::vector<std::string> components;
};

struct Package {
  std::string name;
  std::string version;
  std::string arch;
  std::string filename;
  std::string sha256;
  std::string depends;
  std::string pre_depends;
  std::string provides;
  std::string description;
  std::string source_uri;
  uint64_t size = 0;

  [[nodiscard]] bool usable_arch() const {
    return arch == kArch || arch == "all";
  }
};

[[nodiscard]] constexpr bool provided_by_daveos(std::string_view name) {
  return name == "libc6" || name == "libc-bin" || name == "libgcc-s1" ||
         name == "libcrypt1";
}

}  // namespace apt
