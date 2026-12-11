#pragma once

/*
 * flat_hash_map -> std::unordered_map for DaveOS Phaser builds.
 * Supports ADL AbslHashValue keys and heterogeneous string_view lookup for
 * std::string-keyed maps.
 */

#include "absl/container/internal/absl_fs_hash.h"

#include <functional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace absl {

template <typename Key, typename T,
          typename Hash = absl_fs_internal::DefaultHash<Key>,
          typename Eq = std::equal_to<Key>>
class flat_hash_map : public std::unordered_map<Key, T, Hash, Eq> {
 public:
  using Base = std::unordered_map<Key, T, Hash, Eq>;
  using Base::Base;
  using Base::begin;
  using Base::end;
  using Base::find;
  using Base::operator[];

  bool contains(const Key& key) const { return Base::find(key) != Base::end(); }
};

template <typename T>
class flat_hash_map<std::string, T> : public std::unordered_map<std::string, T> {
 public:
  using Base = std::unordered_map<std::string, T>;
  using typename Base::const_iterator;
  using typename Base::iterator;
  using Base::Base;
  using Base::begin;
  using Base::end;
  using Base::operator[];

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

  bool contains(const std::string& key) const { return find(key) != end(); }
  bool contains(std::string_view key) const { return find(key) != end(); }
  bool contains(const char* key) const { return find(key) != end(); }
};

}  // namespace absl
