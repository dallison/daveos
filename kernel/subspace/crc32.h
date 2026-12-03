#pragma once

/*
 * IEEE 802.3 CRC32 (poly 0xEDB88320), same as Subspace / Rust clients.
 * Default: the CPU's CRC32 instructions when it has them (cpu.h), else a
 * table. The caller may install an override via crc32_set().
 */

#include <cstddef>
#include <cstdint>

namespace subspace {

using Crc32Fn = uint32_t (*)(uint32_t crc, const uint8_t* data, size_t length);

/* Hardware or table. Pass 0xFFFFFFFF in, invert (~) the result. */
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
