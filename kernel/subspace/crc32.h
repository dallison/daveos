#pragma once

/*
 * IEEE 802.3 CRC32 (poly 0xEDB88320), same as Subspace / Rust clients.
 * Default on aarch64: CRC32B/W/X instructions. Table fallback elsewhere,
 * or when the caller installs an override via subspace_crc32_set().
 */

#include <cstddef>
#include <cstdint>

namespace subspace {

using Crc32Fn = uint32_t (*)(uint32_t crc, const uint8_t* data, size_t length);

/* Hardware (aarch64) or table. Pass 0xFFFFFFFF in, invert (~) the result. */
[[nodiscard]] uint32_t crc32_default(uint32_t crc, const uint8_t* data,
                                     size_t length);

/* Active implementation (default until overridden). */
[[nodiscard]] Crc32Fn crc32_fn();

/* nullptr restores crc32_default. */
void crc32_set(Crc32Fn fn);

inline uint32_t crc32(uint32_t crc, const uint8_t* data, size_t length) {
  return crc32_fn()(crc, data, length);
}

}  // namespace subspace
