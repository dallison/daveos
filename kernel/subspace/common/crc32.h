// Copyright 2026 David Allison
// DaveOS shim: map upstream SubspaceCRC32 onto the local CRC32 helper.

#pragma once

#include "subspace/crc32.h"

#include <cstddef>
#include <cstdint>

namespace subspace {

inline uint32_t SubspaceCRC32(uint32_t crc, const uint8_t *data, size_t length) {
  return crc32(crc, data, length);
}

} // namespace subspace
