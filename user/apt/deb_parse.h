// SPDX-License-Identifier: Apache-2.0
// Paragraph scanner used by Packages and dpkg status files.

#pragma once

#include "deb.h"
#include "fs.h"

#include <string>
#include <string_view>
#include <utility>

namespace apt {

template <typename Fn>
void for_each_paragraph(std::string_view text, Fn&& fn) {
  Paragraph cur;
  std::string key;
  std::string value;
  auto flush_field = [&]() {
    if (!key.empty()) {
      cur.set(std::move(key), std::move(value));
      key.clear();
      value.clear();
    }
  };
  auto flush_para = [&]() {
    flush_field();
    if (!cur.empty()) {
      fn(cur);
      cur = Paragraph{};
    }
  };
  size_t i = 0;
  while (i < text.size()) {
    size_t eol = text.find('\n', i);
    if (eol == std::string_view::npos) {
      eol = text.size();
    }
    std::string_view line = text.substr(i, eol - i);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    i = eol < text.size() ? eol + 1 : text.size();
    if (line.empty()) {
      flush_para();
      continue;
    }
    if (line.front() == ' ' || line.front() == '\t') {
      if (!key.empty()) {
        value.push_back('\n');
        value.append(trim(line));
      }
      continue;
    }
    flush_field();
    size_t colon = line.find(':');
    if (colon == std::string_view::npos) {
      continue;
    }
    key = trim(line.substr(0, colon));
    value = trim(line.substr(colon + 1));
  }
  flush_para();
}

}  // namespace apt
