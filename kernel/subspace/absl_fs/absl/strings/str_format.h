#pragma once

/*
 * Freestanding StrFormat for DaveOS Phaser builds (snprintf-backed).
 * Converts std::string / std::string_view arguments to C strings safely
 * (even when string_view is not null-terminated) before formatting.
 */

#include <cstdio>
#include <string>
#include <string_view>
#include <type_traits>

namespace absl {
namespace absl_fs_internal {

struct HeldString {
  std::string storage;
  const char* c_str() const { return storage.c_str(); }
};

inline HeldString HoldArg(std::string_view sv) {
  return HeldString{std::string(sv)};
}
inline const char* HoldArg(const std::string& s) { return s.c_str(); }
inline const char* HoldArg(const char* s) { return s != nullptr ? s : ""; }

template <typename T>
  requires(!std::is_same_v<std::decay_t<T>, std::string_view> &&
           !std::is_same_v<std::decay_t<T>, std::string> &&
           !std::is_same_v<std::decay_t<T>, const char*> &&
           !std::is_same_v<std::decay_t<T>, char*>)
inline T HoldArg(T v) {
  return v;
}

inline const char* UnwrapArg(const HeldString& h) { return h.c_str(); }

template <typename T>
inline T UnwrapArg(T v) {
  return v;
}

template <typename... Held>
inline std::string FormatHeld(const char* fmt, const Held&... held) {
  char stack_buf[256];
  int needed = std::snprintf(stack_buf, sizeof(stack_buf), fmt,
                             UnwrapArg(held)...);
  if (needed < 0) {
    return std::string(fmt != nullptr ? fmt : "");
  }
  if (static_cast<size_t>(needed) < sizeof(stack_buf)) {
    return std::string(stack_buf, static_cast<size_t>(needed));
  }
  std::string out(static_cast<size_t>(needed), '\0');
  std::snprintf(out.data(), out.size() + 1, fmt, UnwrapArg(held)...);
  return out;
}

}  // namespace absl_fs_internal

inline std::string StrFormat(const char* fmt) {
  return std::string(fmt != nullptr ? fmt : "");
}

template <typename... Args>
inline std::string StrFormat(const char* fmt, const Args&... args) {
  return absl_fs_internal::FormatHeld(fmt, absl_fs_internal::HoldArg(args)...);
}

}  // namespace absl
