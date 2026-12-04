// SPDX-License-Identifier: Apache-2.0

#include "history.h"

#include <cerrno>
#include <cstdio>

namespace davedb {

void History::set_limit(size_t limit) {
  limit_ = limit;
  trim();
}

void History::trim() {
  if (entries_.size() > limit_) {
    size_t extra = entries_.size() - limit_;
    entries_.erase(entries_.begin(),
                   entries_.begin() + static_cast<std::ptrdiff_t>(extra));
    dropped_ += extra;
  }
}

void History::add(std::string_view line) {
  if (line.find_first_not_of(" \t") == std::string_view::npos) {
    return;
  }
  if (!entries_.empty() && entries_.back() == line) {
    return;
  }
  entries_.emplace_back(line);
  trim();
}

std::optional<size_t> History::search_backward(std::string_view needle,
                                               size_t before) const {
  size_t i = before < entries_.size() ? before : entries_.size();
  while (i > 0) {
    i--;
    if (entries_[i].find(needle) != std::string::npos) {
      return i;
    }
  }
  return std::nullopt;
}

Status History::load(const std::string& path) {
  FILE* f = fopen(path.c_str(), "r");
  if (f == nullptr) {
    if (errno == ENOENT) {
      return {};
    }
    return fail_errno(path);
  }
  char buf[1024];
  while (fgets(buf, sizeof(buf), f) != nullptr) {
    std::string_view line = buf;
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
      line.remove_suffix(1);
    }
    add(line);
  }
  fclose(f);
  return {};
}

Status History::save(const std::string& path) const {
  FILE* f = fopen(path.c_str(), "w");
  if (f == nullptr) {
    return fail_errno(path);
  }
  for (const std::string& line : entries_) {
    fputs(line.c_str(), f);
    fputc('\n', f);
  }
  if (fclose(f) != 0) {
    return fail_errno(path);
  }
  return {};
}

}  // namespace davedb
