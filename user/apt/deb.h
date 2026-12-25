// SPDX-License-Identifier: Apache-2.0
// Debian control paragraphs, sources.list, and dependency groups.

#pragma once

#include "types.h"

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace apt {

class Paragraph {
 public:
  void set(std::string key, std::string value);
  [[nodiscard]] const std::string* get(std::string_view key) const;
  [[nodiscard]] bool empty() const { return fields_.empty(); }

 private:
  std::map<std::string, std::string> fields_;
};

template <typename Fn>
void for_each_paragraph(std::string_view text, Fn&& fn);

[[nodiscard]] std::vector<Paragraph> parse_paragraphs(std::string_view text);
[[nodiscard]] Result<std::vector<Source>> load_sources();
[[nodiscard]] std::string join_uri(std::string_view uri, std::string_view path);
[[nodiscard]] std::string lists_name(const Source& src, std::string_view component,
                                     std::string_view file);
[[nodiscard]] std::string release_sha256(std::string_view release,
                                         std::string_view want);
[[nodiscard]] Package package_from(const Paragraph& p, std::string_view uri);
[[nodiscard]] std::vector<std::vector<std::string>> parse_depends(
    std::string_view text);

}  // namespace apt

#include "deb_parse.h"
