// SPDX-License-Identifier: Apache-2.0
// HTTPS fetches for InRelease, Packages, and .deb archives.

#pragma once

#include "types.h"

#include <string>
#include <string_view>

namespace apt {

class Fetcher {
 public:
  [[nodiscard]] Result<std::string> body(std::string_view url) const;
  [[nodiscard]] Status to_file(std::string_view url, std::string_view path) const;
};

}  // namespace apt
