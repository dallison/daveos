// SPDX-License-Identifier: Apache-2.0
// Loaded Packages index and installed-name set.

#pragma once

#include "types.h"

#include <map>
#include <set>
#include <string>
#include <string_view>

namespace apt {

class Index {
 public:
  [[nodiscard]] static Result<Index> load();

  [[nodiscard]] const Package* find(std::string_view name) const;
  [[nodiscard]] const Package* provider(std::string_view name) const;
  [[nodiscard]] size_t size() const { return packages_.size(); }
  [[nodiscard]] const std::map<std::string, Package>& packages() const {
    return packages_;
  }

 private:
  std::map<std::string, Package> packages_;
};

[[nodiscard]] std::set<std::string> installed_names();

}  // namespace apt
