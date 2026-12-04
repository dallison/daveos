// SPDX-License-Identifier: Apache-2.0
// Command history: what the line editor recalls and what "history" lists.

#pragma once

#include "result.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace davedb {

class History {
 public:
  // Oldest entries are dropped past |limit|. 0 keeps nothing.
  void set_limit(size_t limit);
  size_t limit() const { return limit_; }

  // Blank lines and an immediate repeat of the last entry are not added.
  void add(std::string_view line);

  size_t size() const { return entries_.size(); }
  const std::string& at(size_t index) const { return entries_[index]; }
  // Number of the oldest entry still held; entries count up from 1.
  size_t first_number() const { return dropped_ + 1; }

  // Newest entry before |before| that contains |needle|.
  std::optional<size_t> search_backward(std::string_view needle,
                                        size_t before) const;

  // A missing file is not an error: there is no history yet.
  Status load(const std::string& path);
  Status save(const std::string& path) const;

 private:
  void trim();

  std::vector<std::string> entries_;
  size_t limit_ = 500;
  size_t dropped_ = 0;
};

}  // namespace davedb
