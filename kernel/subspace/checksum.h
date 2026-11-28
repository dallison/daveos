#pragma once

/*
 * Message checksum helpers (Subspace-compatible CRC32 over prefix fields +
 * payload). checksum_size is bytes stored at MessagePrefix::checksum (4 for
 * the default CRC32).
 */

#include "subspace/crc32.h"
#include "subspace/shm_layout.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace subspace {

inline constexpr int64_t kChecksummedMessageFlags =
    kMessageActivate | kMessageHasChecksum;

/* Prefix bytes from slot_id through (but not including) checksum, with
 * flags masked to kChecksummedMessageFlags. */
inline uint32_t checksum_prefix_fields(const MessagePrefix& prefix) {
  uint8_t bytes[offsetof(MessagePrefix, checksum) -
                offsetof(MessagePrefix, slot_id)];
  std::memcpy(bytes,
              reinterpret_cast<const uint8_t*>(&prefix) +
                  offsetof(MessagePrefix, slot_id),
              sizeof(bytes));
  constexpr size_t k_flags_off =
      offsetof(MessagePrefix, flags) - offsetof(MessagePrefix, slot_id);
  int64_t flags = 0;
  std::memcpy(&flags, bytes + k_flags_off, sizeof(flags));
  flags &= kChecksummedMessageFlags;
  std::memcpy(bytes + k_flags_off, &flags, sizeof(flags));
  return crc32(0xFFFFFFFFu, bytes, sizeof(bytes));
}

inline uint32_t message_checksum(const MessagePrefix& prefix,
                                const void* payload, size_t payload_size,
                                int32_t checksum_size, int32_t metadata_size) {
  uint32_t c = checksum_prefix_fields(prefix);
  if (checksum_size < 4) {
    checksum_size = 4;
  }
  if (metadata_size > 0) {
    const uint8_t* meta =
        reinterpret_cast<const uint8_t*>(&prefix) +
        offsetof(MessagePrefix, checksum) +
        static_cast<size_t>(checksum_size);
    const uint8_t* end =
        reinterpret_cast<const uint8_t*>(&prefix) + sizeof(prefix);
    size_t avail = static_cast<size_t>(end - meta);
    size_t n = static_cast<size_t>(metadata_size);
    if (n > avail) {
      n = avail;
    }
    c = crc32(c, meta, n);
  }
  if (payload != nullptr && payload_size > 0) {
    c = crc32(c, static_cast<const uint8_t*>(payload), payload_size);
  }
  return ~c;
}

inline void set_message_checksum(MessagePrefix* prefix, const void* payload,
                                 size_t payload_size, int32_t checksum_size,
                                 int32_t metadata_size) {
  if (prefix == nullptr || checksum_size < 4) {
    return;
  }
  prefix->SetHasChecksum();
  prefix->checksum_size = static_cast<uint16_t>(checksum_size);
  prefix->metadata_size =
      static_cast<uint16_t>(metadata_size < 0 ? 0 : metadata_size);
  prefix->checksum = message_checksum(*prefix, payload, payload_size,
                                      checksum_size, metadata_size);
}

inline bool message_checksum_ok(const MessagePrefix& prefix,
                                const void* payload, size_t payload_size) {
  if (!prefix.HasChecksum()) {
    return true;
  }
  int32_t cs = prefix.checksum_size != 0 ? prefix.checksum_size : 4;
  uint32_t expect =
      message_checksum(prefix, payload, payload_size, cs, prefix.metadata_size);
  return prefix.checksum == expect;
}

}  // namespace subspace
