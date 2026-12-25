// SPDX-License-Identifier: Apache-2.0
// File helpers for apt lists, archives, and hashes.

#pragma once

#include "types.h"

#include <sys/stat.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace apt {

[[nodiscard]] std::string trim(std::string_view s);
[[nodiscard]] std::string lower(std::string s);
[[nodiscard]] Status mkdir_p(std::string_view path, mode_t mode);
[[nodiscard]] Result<std::vector<uint8_t>> read_file(std::string_view path);
[[nodiscard]] Status write_file(std::string_view path,
                                std::span<const uint8_t> bytes);
[[nodiscard]] std::string sha256_hex(std::span<const uint8_t> bytes);
[[nodiscard]] Result<uint64_t> parse_u64(std::string_view s);

}  // namespace apt
