#pragma once

/*
 * Whole-buffer compress/decompress for gzip, bzip2, xz, zstd, lz4, and
 * brotli. tar, zip, and the standalone tools share this API.
 */

#include <cstdint>
#include <string_view>
#include <vector>

namespace codec {

enum class Kind {
  None,
  Gzip,
  Bzip2,
  Xz,
  Zstd,
  Lz4,
  Brotli,
};

[[nodiscard]] Kind detect(const uint8_t* data, size_t n);
[[nodiscard]] Kind from_suffix(std::string_view name);
[[nodiscard]] const char* suffix(Kind kind);
[[nodiscard]] const char* name(Kind kind);

[[nodiscard]] bool compress(Kind kind, const uint8_t* in, size_t n,
                            std::vector<uint8_t>* out);
[[nodiscard]] bool decompress(Kind kind, const uint8_t* in, size_t n,
                              std::vector<uint8_t>* out);

}  // namespace codec
