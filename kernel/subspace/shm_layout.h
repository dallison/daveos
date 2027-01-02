#pragma once

/*
 * DaveOS Subspace SHM layout: upstream ChannelControlBlock v6 and lock-free
 * protocol types. Create-time slot counts remain the real per-channel limit.
 *
 * Algorithm headers live under subspace/common/ (vendored from upstream
 * Subspace). Do not reimplement claim/publish/subscribe here.
 */

/* Upstream shared-memory caps. Slot count is still chosen at create time.
 * Channel names stay 64 bytes (kMaxChannelName). Every client must be built
 * with the same values. */
#ifndef SUBSPACE_MAX_CHANNELS
#define SUBSPACE_MAX_CHANNELS 1024
#endif
#ifndef SUBSPACE_MAX_SLOT_OWNERS
#define SUBSPACE_MAX_SLOT_OWNERS 1024
#endif
#ifndef SUBSPACE_MAX_BUFFERS
#define SUBSPACE_MAX_BUFFERS 341
#endif
#ifndef SUBSPACE_MAX_VCHAN_ID
#define SUBSPACE_MAX_VCHAN_ID 1023
#endif

#include "common/shm_layout.h"
#include "common/channel_view.h"
#include "common/publish.h"
#include "common/slot_search.h"
#include "common/subscribe.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

namespace subspace {

/* DaveOS aliases kept for existing call sites. */
inline constexpr int kDaveOsMaxChannels = kMaxChannels;
inline constexpr int kDaveOsMaxSlotOwners = kMaxSlotOwners;
inline constexpr int kDaveOsMaxBuffers = static_cast<int>(kMaxBuffers);

/* Prefix reservation including checksum and metadata extensions. */
inline int32_t ChannelPrefixSize(int32_t checksum_size, int32_t metadata_size) {
  if (checksum_size < 0) {
    checksum_size = 0;
  }
  if (metadata_size < 0) {
    metadata_size = 0;
  }
  return PrefixSize(checksum_size, metadata_size);
}

inline constexpr size_t SlotStride(int64_t slot_size,
                                   int32_t prefix_size = 64) {
  if (slot_size < 0) {
    slot_size = 0;
  }
  if (prefix_size < static_cast<int32_t>(sizeof(MessagePrefix))) {
    prefix_size = static_cast<int32_t>(sizeof(MessagePrefix));
  }
  return static_cast<size_t>(
      Aligned(static_cast<int64_t>(prefix_size) + slot_size));
}

inline constexpr int64_t AlignedSlotSize(int64_t slot_size) {
  if (slot_size < 0) {
    slot_size = 0;
  }
  return Aligned(slot_size);
}

inline int64_t ExpandSlotSize(int64_t slot_size) {
  if (slot_size < 1) {
    slot_size = 1;
  }
  static constexpr double multipliers[] = {2.0,   1.5,    1.25,
                                           1.125, 1.0625, 1.03125};
  static constexpr int64_t size_ranges[] = {4096, 16384, 65536, 262144,
                                            1048576};
  size_t i = 0;
  for (; i < sizeof(size_ranges) / sizeof(size_ranges[0]); i++) {
    if (slot_size <= size_ranges[i]) {
      break;
    }
  }
  double grown = static_cast<double>(slot_size) * multipliers[i];
  return AlignedSlotSize(static_cast<int64_t>(grown));
}

inline constexpr size_t BufferSizeBytes(int64_t slot_size, int num_slots,
                                        int32_t prefix_size = 64) {
  if (num_slots < 1) {
    num_slots = 1;
  }
  return SlotStride(slot_size, prefix_size) * static_cast<size_t>(num_slots);
}

inline constexpr size_t PrefixBufferSizeBytes(int num_slots,
                                              int32_t prefix_size = 64) {
  if (num_slots < 1) {
    num_slots = 1;
  }
  if (prefix_size < static_cast<int32_t>(sizeof(MessagePrefix))) {
    prefix_size = static_cast<int32_t>(sizeof(MessagePrefix));
  }
  size_t n = static_cast<size_t>(num_slots);
  size_t raw = static_cast<size_t>(prefix_size) * n + sizeof(uint64_t) * n;
  return static_cast<size_t>(Aligned(static_cast<int64_t>(raw)));
}

inline constexpr size_t SplitHandleTableOffset(int num_slots,
                                               int32_t prefix_size = 64) {
  if (num_slots < 1) {
    num_slots = 1;
  }
  if (prefix_size < static_cast<int32_t>(sizeof(MessagePrefix))) {
    prefix_size = static_cast<int32_t>(sizeof(MessagePrefix));
  }
  return static_cast<size_t>(prefix_size) * static_cast<size_t>(num_slots);
}

inline constexpr size_t PayloadBufferSizeBytes(int64_t slot_size, int num_slots) {
  if (num_slots < 1) {
    num_slots = 1;
  }
  return static_cast<size_t>(AlignedSlotSize(slot_size)) *
         static_cast<size_t>(num_slots);
}

inline constexpr size_t SplitPayloadOffset(int64_t slot_size, int slot_id) {
  return static_cast<size_t>(AlignedSlotSize(slot_size)) *
         static_cast<size_t>(slot_id < 0 ? 0 : slot_id);
}

inline constexpr size_t SplitPrefixOffset(int slot_id,
                                          int32_t prefix_size = 64) {
  if (prefix_size < static_cast<int32_t>(sizeof(MessagePrefix))) {
    prefix_size = static_cast<int32_t>(sizeof(MessagePrefix));
  }
  return static_cast<size_t>(prefix_size) *
         static_cast<size_t>(slot_id < 0 ? 0 : slot_id);
}

/* Metadata lives immediately after the checksum bytes in the prefix. */
inline void *PrefixMetadata(MessagePrefix *prefix, int32_t checksum_size) {
  if (prefix == nullptr) {
    return nullptr;
  }
  if (checksum_size < 0) {
    checksum_size = 0;
  }
  return reinterpret_cast<char *>(&prefix->checksum) + checksum_size;
}

inline const void *PrefixMetadata(const MessagePrefix *prefix,
                                  int32_t checksum_size) {
  if (prefix == nullptr) {
    return nullptr;
  }
  if (checksum_size < 0) {
    checksum_size = 0;
  }
  return reinterpret_cast<const char *>(&prefix->checksum) + checksum_size;
}

inline constexpr size_t BcbSizeBytes() { return sizeof(BufferControlBlock); }

inline size_t ScbSizeBytes() { return sizeof(SystemControlBlock); }

inline size_t CcbSizeBytes(int num_slots) { return CcbSize(num_slots); }

inline size_t CcbSizeBytes(int num_slots, uint64_t queue_arena) {
  return CcbSize(num_slots, queue_arena);
}

/* Contiguous MessagePrefix + payload for one slot. */
inline constexpr size_t kMessagePrefixSize = sizeof(MessagePrefix);

/*
 * Zero |buf| and build a ready CCB the way the upstream server does
 * (see ServerChannel allocation). |slot_size| is kept only for callers that
 * still pass it; payload capacity lives in the BCB / buffer arenas.
 */
inline void InitCcb(void *buf, size_t size, const char *name, int num_slots,
                    int32_t /*slot_size*/,
                    uint64_t subscriber_queue_arena_size = 0) {
  if (buf == nullptr || num_slots < 1) {
    return;
  }
  const size_t need = CcbSize(num_slots, subscriber_queue_arena_size);
  if (size < need) {
    return;
  }
  std::memset(buf, 0, size);
  auto *ccb = static_cast<ChannelControlBlock *>(buf);
  if (name != nullptr) {
    size_t n = std::strlen(name);
    if (n >= kMaxChannelName) {
      n = kMaxChannelName - 1;
    }
    std::memcpy(ccb->channel_name, name, n);
  }
  ccb->num_slots = num_slots;
  ccb->subscriber_queue_size = 0;
  ccb->version = kChannelControlBlockVersion;
  ccb->ordinals.Init(1);
  ccb->buffer_index = 0;
  ccb->num_buffers.store(0, std::memory_order_relaxed);
  new (&ccb->subscribers) AtomicBitSet<kMaxSlotOwners>();
  new (&ccb->reliable_subscribers) AtomicBitSet<kMaxSlotOwners>();
  new (&ccb->num_subs) SubscriberCounter();
  new (&ccb->subscriber_cleanup_generation) SubscriberCleanupGeneration();
  for (int i = 0; i < kMaxSlotOwners; i++) {
    ccb->sub_vchan_ids[static_cast<size_t>(i)] = -1;
  }

  auto *queue_index = new (reinterpret_cast<char *>(ccb) +
                           SlotQueueIndexOffset(num_slots))
      AvailableSlotQueueIndex;
  queue_index->next_offset.store(0, std::memory_order_relaxed);
  for (auto &offset : queue_index->offsets) {
    offset.store(kInvalidSlotQueueOffset, std::memory_order_relaxed);
  }
  for (auto &active : queue_index->active_publishers) {
    active.store(0, std::memory_order_relaxed);
  }

  for (int32_t i = 0; i < num_slots; i++) {
    MessageSlot *slot = &ccb->slots[i];
    slot->id = i;
    slot->refs.store(0, std::memory_order_relaxed);
    slot->ordinal.store(0, std::memory_order_relaxed);
    slot->message_size.store(0, std::memory_order_relaxed);
    slot->vchan_id.store(-1, std::memory_order_relaxed);
    slot->buffer_index.store(-1, std::memory_order_relaxed);
    slot->timestamp.store(0, std::memory_order_relaxed);
    slot->flags.store(0, std::memory_order_relaxed);
    slot->bridged_slot_id.store(-1, std::memory_order_relaxed);
    new (&slot->sub_owners) AtomicBitSet<kMaxSlotOwners>();
    new (&slot->pending_subs) AtomicBitSet<kMaxSlotOwners>();
  }

  new (reinterpret_cast<char *>(ccb) + RetiredSlotsOffset(num_slots))
      InPlaceAtomicBitset(static_cast<size_t>(num_slots));
  auto *free_bits = new (reinterpret_cast<char *>(ccb) +
                         FreeSlotsOffset(num_slots))
      InPlaceAtomicBitset(static_cast<size_t>(num_slots));
  free_bits->SetAll();
  for (int i = 0; i < kMaxSlotOwners; i++) {
    new (reinterpret_cast<char *>(ccb) + AvailableSlotsOffset(num_slots, i))
        InPlaceAtomicBitset(static_cast<size_t>(num_slots));
  }
}

} // namespace subspace
