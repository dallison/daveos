#pragma once

/* Freestanding absl::StrCat for DaveOS Phaser builds. */

#include <cstdio>
#include <string>
#include <string_view>
#include <type_traits>

namespace absl {
namespace absl_fs_internal {

inline void AppendPiece(std::string& out, std::string_view sv) {
  out.append(sv.data(), sv.size());
}

inline void AppendPiece(std::string& out, const std::string& s) {
  out.append(s);
}

inline void AppendPiece(std::string& out, const char* s) {
  if (s != nullptr) {
    out.append(s);
  }
}

inline void AppendPiece(std::string& out, char c) { out.push_back(c); }

template <typename T>
  requires(std::is_integral_v<T> && !std::is_same_v<T, bool> &&
           !std::is_same_v<T, char>)
inline void AppendPiece(std::string& out, T v) {
  char buf[32];
  if constexpr (std::is_signed_v<T>) {
    std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(v));
  } else {
    std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(v));
  }
  out.append(buf);
}

inline void AppendPiece(std::string& out, bool v) {
  out.append(v ? "1" : "0");
}

template <typename T>
  requires std::is_floating_point_v<T>
inline void AppendPiece(std::string& out, T v) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%g", static_cast<double>(v));
  out.append(buf);
}

}  // namespace absl_fs_internal

template <typename... Args>
inline std::string StrCat(const Args&... args) {
  std::string out;
  (absl_fs_internal::AppendPiece(out, args), ...);
  return out;
}

}  // namespace absl
