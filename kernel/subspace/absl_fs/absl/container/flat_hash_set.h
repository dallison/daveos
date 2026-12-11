#pragma once

/*
 * flat_hash_set -> std::unordered_set for DaveOS Phaser builds.
 * Supports ADL AbslHashValue keys and heterogeneous string_view lookup for
 * std::string sets.
 */

#include "absl/container/internal/absl_fs_hash.h"

#include <functional>
#include <string>
#include <string_view>
#include <unordered_set>

namespace absl {

template <typename Key, typename Hash = absl_fs_internal::DefaultHash<Key>,
          typename Eq = std::equal_to<Key>>
class flat_hash_set : public std::unordered_set<Key, Hash, Eq> {
 public:
  using Base = std::unordered_set<Key, Hash, Eq>;
  using Base::Base;
  using Base::begin;
  using Base::end;
  using Base::find;

  bool contains(const Key& key) const { return Base::find(key) != Base::end(); }
};

template <>
class flat_hash_set<std::string> : public std::unordered_set<std::string> {
 public:
  using Base = std::unordered_set<std::string>;
  using typename Base::const_iterator;
  using typename Base::iterator;
  using Base::Base;
  using Base::begin;
  using Base::end;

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
