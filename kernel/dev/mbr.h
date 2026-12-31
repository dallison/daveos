#pragma once

#include "partition_table.h"

/* Used by userspace storage drivers and the built-in recovery disk path.
 * Only DOS primary entries; a protective GPT is not a usable DOS volume. */
inline DaveosPartitionTable parse_mbr(const uint8_t* sector, uint32_t blocks) {
  DaveosPartitionTable table{};
  if (sector[510] != 0x55 || sector[511] != 0xaa || sector[450] == 0xee) {
    return table;
  }
  auto le32 = [](const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) |
           (uint32_t(p[3]) << 24);
  };
  for (unsigned i = 0; i < DAVEOS_PARTITION_SLOTS; ++i) {
    const uint8_t* entry = sector + 446 + 16 * i;
    const uint32_t start = le32(entry + 8);
    const uint32_t count = le32(entry + 12);
    if (!entry[4] || !start || !count || start >= blocks || count > blocks - start) {
      continue;
    }
    table.slots[i] = {start, count};
  }
  return table;
}
