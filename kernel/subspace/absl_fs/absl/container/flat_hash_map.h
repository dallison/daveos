#pragma once

/*
 * flat_hash_map → std::unordered_map for DaveOS Phaser builds.
 * Provides find(std::string_view) for string-keyed maps (DaveCC's
 * unordered_map has no transparent heterogeneous lookup).
 */

#include <functional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace absl {

template <typename Key, typename T, typename Hash = std::hash<Key>,
          typename Eq = std::equal_to<Key>>
class flat_hash_map : public std::unordered_map<Key, T, Hash, Eq> {
 public:
  using Base = std::unordered_map<Key, T, Hash, Eq>;
  using Base::Base;
  using Base::find;
  using Base::operator[];
  using Base::end;
  using Base::begin;
};

template <typename T>
class flat_hash_map<std::string, T> : public std::unordered_map<std::string, T> {
 public:
  using Base = std::unordered_map<std::string, T>;
  using typename Base::iterator;
  using typename Base::const_iterator;
  using Base::Base;
  using Base::operator[];
  using Base::end;
  using Base::begin;

  iterator find(const std::string& key) { return Base::find(key); }
  const_iterator find(const std::string& key) const { return Base::find(key); }

  iterator find(std::string_view key) {
    return Base::find(std::string(key));
  }
  const_iterator find(std::string_view key) const {
    return Base::find(std::string(key));
  }

  iterator find(const char* key) { return find(std::string_view(key)); }
  const_iterator find(const char* key) const {
    return find(std::string_view(key));
  }
};

}  // namespace absl
