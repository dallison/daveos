#pragma once

/*
 * Minimal AbslHashValue / std::hash bridge for DaveOS freestanding containers.
 */

#include <cstddef>
#include <functional>
#include <type_traits>
#include <utility>

namespace absl {
namespace absl_fs_internal {

struct HashState {
  size_t value = 14695981039346656037ULL;

  void mix(size_t h) {
    value ^= h + 0x9e3779b97f4a7c15ULL + (value << 6) + (value >> 2);
  }

  template <typename T>
  static HashState combine_one(HashState state, const T& v) {
    if constexpr (requires { std::hash<T>{}(v); }) {
      state.mix(std::hash<T>{}(v));
    } else {
      state = AbslHashValue(std::move(state), v);
    }
    return state;
  }

  template <typename... Ts>
  static HashState combine(HashState state, const Ts&... vs) {
    ((state = combine_one(std::move(state), vs)), ...);
    return state;
  }
};

template <typename Key>
struct DefaultHash {
  size_t operator()(const Key& key) const {
    if constexpr (requires { std::hash<Key>{}(key); }) {
      return std::hash<Key>{}(key);
    } else {
      return AbslHashValue(HashState{}, key).value;
    }
  }
};

}  // namespace absl_fs_internal
}  // namespace absl
