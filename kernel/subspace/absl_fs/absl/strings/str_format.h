#pragma once

/*
 * Minimal StrFormat for DaveOS Phaser builds (snprintf-backed).
 * Only the call shapes Phaser uses today.
 */

#include <cstdio>
#include <string>
#include <string_view>
#include <type_traits>

namespace absl {
namespace absl_fs_internal {

inline int as_int(int v) { return v; }
inline int as_int(unsigned v) { return static_cast<int>(v); }
inline int as_int(long v) { return static_cast<int>(v); }
inline int as_int(unsigned long v) { return static_cast<int>(v); }
inline int as_int(long long v) { return static_cast<int>(v); }
inline int as_int(unsigned long long v) { return static_cast<int>(v); }

}  // namespace absl_fs_internal

/* Phaser's only %s call site: "Unknown phaser message type '%s'". */
inline std::string StrFormat(const char* /*fmt*/, std::string_view s) {
  std::string out = "Unknown phaser message type '";
  out.append(s.data(), s.size());
  out.push_back('\'');
  return out;
}

inline std::string StrFormat(const char* fmt, const std::string& s) {
  return StrFormat(fmt, std::string_view(s));
}

inline std::string StrFormat(const char* fmt, const char* s) {
  return StrFormat(fmt, std::string_view(s ? s : ""));
}

template <typename A, typename B>
  requires std::is_integral_v<A> && std::is_integral_v<B>
inline std::string StrFormat(const char* fmt, A a, B b) {
  char buf[256];
  std::snprintf(buf, sizeof(buf), fmt, absl_fs_internal::as_int(a),
                absl_fs_internal::as_int(b));
  return std::string(buf);
}

template <typename A, typename B, typename C>
  requires std::is_integral_v<A> && std::is_integral_v<B> &&
           std::is_integral_v<C>
inline std::string StrFormat(const char* fmt, A a, B b, C c) {
  char buf[256];
  std::snprintf(buf, sizeof(buf), fmt, absl_fs_internal::as_int(a),
                absl_fs_internal::as_int(b), absl_fs_internal::as_int(c));
  return std::string(buf);
}

}  // namespace absl
