#pragma once

/*
 * Message checksum helpers (Subspace-compatible CRC32 over prefix fields +
 * payload). Prefer common/message_checksum.h when both are available; this
 * keeps the DaveOS call-site names.
 */

#include "subspace/shm_layout.h"
#include "common/message_checksum.h"

#include <cstddef>
#include <cstdint>

namespace subspace {

inline void set_message_checksum(MessagePrefix *prefix, const void *payload,
                                 size_t payload_size, int32_t checksum_size,
                                 int32_t metadata_size) {
  if (prefix == nullptr || checksum_size < 4) {
    return;
  }
  prefix->SetHasChecksum();
  prefix->checksum_size = static_cast<uint16_t>(checksum_size);
  prefix->metadata_size =
      static_cast<uint16_t>(metadata_size < 0 ? 0 : metadata_size);
  SetMessageChecksum(prefix, payload, payload_size, checksum_size,
                     metadata_size);
}

inline bool message_checksum_ok(const MessagePrefix &prefix,
                                const void *payload, size_t payload_size) {
  if (!prefix.HasChecksum()) {
    return true;
  }
  int32_t cs = prefix.checksum_size != 0 ? prefix.checksum_size : 4;
  return MessageChecksumMatches(&prefix, payload, payload_size, cs,
                                prefix.metadata_size);
}

} // namespace subspace
