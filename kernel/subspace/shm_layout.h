#pragma once

/*
 * DaveOS Subspace SHM layout v2 (local rings + multi-buffer resize +
 * optional split buffers).
 *
 * Header offsets through version@72 match Subspace ChannelControlBlock so
 * hexdumps stay familiar; the rest is a DaveOS-sized subset (no vchan
 * ordinals, no per-slot owner bitsets, no subscriber queues).
 *
 * Resize grows slot_size by attaching a new message buffer (bufN). In-flight
 * messages keep their buffer_index; new publishes use the newest buffer.
 *
 * Split buffers: each generation is a prefix arena
 *   [MessagePrefix x num_slots]
 * plus a payload arena
 *   [payload x num_slots]
 * (or userland-callback payloads). Contiguous mode keeps prefix+payload in
 * one stride per slot.
 */

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace subspace {

inline constexpr int kDaveOsMaxChannels = 64;
inline constexpr int kDaveOsMaxSlotOwners = 64;
inline constexpr int kDaveOsMaxBuffers = 16;
inline constexpr size_t kMaxChannelName = 64;
inline constexpr size_t kMessagePrefixSize = 64;
/* Distinct from Subspace kChannelControlBlockVersion (6). */
inline constexpr uint32_t kDaveOsCcbVersion = 2;

constexpr int kMessageActivate = 1;
constexpr int kMessageHasChecksum = 4;

struct MessagePrefix {
  int32_t padding;
  int32_t slot_id;
  uint64_t message_size;
  uint64_t ordinal;
  uint64_t timestamp;
  int64_t flags;
  int32_t vchan_id;
  uint16_t checksum_size;
  uint16_t metadata_size;
  uint32_t checksum;
  char padding3[64 - 52];

  bool IsActivation() const { return (flags & kMessageActivate) != 0; }
  void SetIsActivation() { flags |= kMessageActivate; }
  bool HasChecksum() const { return (flags & kMessageHasChecksum) != 0; }
  void SetHasChecksum() { flags |= kMessageHasChecksum; }
};
static_assert(sizeof(MessagePrefix) == 64);

struct MessageSlot {
  std::atomic<uint64_t> refs; /* pending subscriber releases */
  std::atomic<uint64_t> ordinal;
  std::atomic<uint64_t> message_size;
  int32_t id;
  int32_t buffer_index; /* which Channel.buffers[] holds the payload */
};

/*
 * Fixed header. Variable regions follow:
 *   MessageSlot slots[num_slots]
 *   uint64_t free_words[BitsToWords(num_slots)]
 *   uint64_t available_words[kDaveOsMaxSlotOwners][BitsToWords(num_slots)]
 */
struct ChannelControlBlock {
  char channel_name[kMaxChannelName];
  int32_t num_slots;
  int32_t slot_size; /* payload bytes (excludes MessagePrefix) */
  uint32_t version;  /* @72 */
  int32_t num_buffers; /* attached message arenas (1..kDaveOsMaxBuffers) */
  std::atomic<uint64_t> next_ordinal;
  std::atomic<uint64_t> total_messages;
  std::atomic<uint64_t> total_bytes;
  std::atomic<uint64_t> total_drops;
  /* Bit i set while subscriber id i is attached (kDaveOsMaxSlotOwners <= 64). */
  std::atomic<uint64_t> active_subscribers;
};
static_assert(offsetof(ChannelControlBlock, version) == 72);
static_assert(kDaveOsMaxSlotOwners <= 64);

struct BufferControlBlock {
  std::atomic<int32_t> refs[kDaveOsMaxBuffers];
  std::atomic<uint64_t> sizes[kDaveOsMaxBuffers];
};

inline constexpr size_t BitsToWords(size_t bits) {
  return bits == 0 ? 0 : (((bits - 1) / 64) + 1);
}

inline size_t SlotStride(int64_t slot_size) {
  if (slot_size < 0) {
    slot_size = 0;
  }
  size_t slot = kMessagePrefixSize + static_cast<size_t>(slot_size);
  return (slot + 63u) & ~size_t{63};
}

/* Align payload size the same way Subspace clients do (64-byte). */
inline int64_t AlignedSlotSize(int64_t slot_size) {
  if (slot_size < 0) {
    slot_size = 0;
  }
  return static_cast<int64_t>((static_cast<size_t>(slot_size) + 63u) &
                              ~size_t{63});
}

/*
 * Growth schedule mirrored from Subspace ExpandSlotSize: smaller sizes
 * double; larger sizes grow more slowly.
 */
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

inline size_t BufferSizeBytes(int64_t slot_size, int num_slots) {
  if (num_slots < 1) {
    num_slots = 1;
  }
  return SlotStride(slot_size) * static_cast<size_t>(num_slots);
}

/* Split: MessagePrefix[num_slots] followed by opaque uint64 handles[num_slots]
 * (for userland allocator callback handle exchange). */
inline size_t PrefixBufferSizeBytes(int num_slots) {
  if (num_slots < 1) {
    num_slots = 1;
  }
  size_t n = static_cast<size_t>(num_slots);
  size_t raw = kMessagePrefixSize * n + sizeof(uint64_t) * n;
  return (raw + 63u) & ~size_t{63};
}

inline size_t SplitHandleTableOffset(int num_slots) {
  if (num_slots < 1) {
    num_slots = 1;
  }
  return kMessagePrefixSize * static_cast<size_t>(num_slots);
}

/* Split: payload-only arena; each slot is AlignedSlotSize bytes. */
inline size_t PayloadBufferSizeBytes(int64_t slot_size, int num_slots) {
  if (num_slots < 1) {
    num_slots = 1;
  }
  return static_cast<size_t>(AlignedSlotSize(slot_size)) *
         static_cast<size_t>(num_slots);
}

inline size_t SplitPayloadOffset(int64_t slot_size, int slot_id) {
  return static_cast<size_t>(AlignedSlotSize(slot_size)) *
         static_cast<size_t>(slot_id < 0 ? 0 : slot_id);
}

inline size_t SplitPrefixOffset(int slot_id) {
  return kMessagePrefixSize * static_cast<size_t>(slot_id < 0 ? 0 : slot_id);
}

inline size_t BcbSizeBytes() { return sizeof(BufferControlBlock); }

inline size_t ScbSizeBytes() {
  /* ChannelCounters: 7 x uint16_t per channel. */
  return sizeof(uint16_t) * 7 * static_cast<size_t>(kDaveOsMaxChannels);
}

inline size_t SlotsOffset() {
  return sizeof(ChannelControlBlock);
}

inline size_t FreeBitsOffset(int num_slots) {
  (void)num_slots;
  return SlotsOffset() +
         sizeof(MessageSlot) * static_cast<size_t>(num_slots < 0 ? 0 : num_slots);
}

inline size_t AvailableBitsOffset(int num_slots, int sub_id) {
  size_t words = BitsToWords(static_cast<size_t>(num_slots < 0 ? 0 : num_slots));
  return FreeBitsOffset(num_slots) + sizeof(uint64_t) * words +
         sizeof(uint64_t) * words * static_cast<size_t>(sub_id);
}

inline size_t CcbSizeBytes(int num_slots) {
  if (num_slots < 1) {
    num_slots = 1;
  }
  return AvailableBitsOffset(num_slots, kDaveOsMaxSlotOwners);
}

inline MessageSlot* CcbSlots(ChannelControlBlock* ccb) {
  return reinterpret_cast<MessageSlot*>(reinterpret_cast<char*>(ccb) +
                                        SlotsOffset());
}

inline uint64_t* CcbFreeWords(ChannelControlBlock* ccb) {
  return reinterpret_cast<uint64_t*>(reinterpret_cast<char*>(ccb) +
                                     FreeBitsOffset(ccb->num_slots));
}

inline uint64_t* CcbAvailableWords(ChannelControlBlock* ccb, int sub_id) {
  return reinterpret_cast<uint64_t*>(
      reinterpret_cast<char*>(ccb) +
      AvailableBitsOffset(ccb->num_slots, sub_id));
}

inline void BitSetInit(uint64_t* words, size_t nbits) {
  size_t nw = BitsToWords(nbits);
  for (size_t i = 0; i < nw; i++) {
    words[i] = 0;
  }
}

inline void BitSetSetAll(uint64_t* words, size_t nbits) {
  size_t nw = BitsToWords(nbits);
  for (size_t i = 0; i < nw; i++) {
    words[i] = ~uint64_t{0};
  }
  if (nbits % 64 != 0 && nw > 0) {
    words[nw - 1] = (uint64_t{1} << (nbits % 64)) - 1;
  }
}

inline bool BitSetClearWasSet(uint64_t* words, size_t bit) {
  size_t word = bit / 64;
  size_t off = bit % 64;
  uint64_t mask = uint64_t{1} << off;
  auto* atom = reinterpret_cast<std::atomic<uint64_t>*>(&words[word]);
  uint64_t old = atom->fetch_and(~mask, std::memory_order_acquire);
  return (old & mask) != 0;
}

inline void BitSetSet(uint64_t* words, size_t bit) {
  size_t word = bit / 64;
  size_t off = bit % 64;
  auto* atom = reinterpret_cast<std::atomic<uint64_t>*>(&words[word]);
  atom->fetch_or(uint64_t{1} << off, std::memory_order_release);
}

inline int BitSetFindFirst(const uint64_t* words, size_t nbits) {
  size_t nw = BitsToWords(nbits);
  for (size_t i = 0; i < nw; i++) {
    auto* atom =
        reinterpret_cast<const std::atomic<uint64_t>*>(&words[i]);
    uint64_t w = atom->load(std::memory_order_acquire);
    if (w == 0) {
      continue;
    }
    /* Portable ffsll. */
    for (int b = 0; b < 64; b++) {
      if ((w >> b) & 1) {
        size_t bit = i * 64 + static_cast<size_t>(b);
        if (bit < nbits) {
          return static_cast<int>(bit);
        }
      }
    }
  }
  return -1;
}

/* Zero |buf| of |size| bytes and build a ready CCB. */
inline void InitCcb(void* buf, size_t size, const char* name, int num_slots,
                    int32_t slot_size) {
  if (buf == nullptr || size < CcbSizeBytes(num_slots) || num_slots < 1) {
    return;
  }
  std::memset(buf, 0, size);
  auto* ccb = static_cast<ChannelControlBlock*>(buf);
  if (name != nullptr) {
    size_t n = std::strlen(name);
    if (n >= kMaxChannelName) {
      n = kMaxChannelName - 1;
    }
    std::memcpy(ccb->channel_name, name, n);
  }
  ccb->num_slots = num_slots;
  ccb->slot_size = slot_size;
  ccb->version = kDaveOsCcbVersion;
  ccb->num_buffers = 1;
  ccb->next_ordinal.store(1, std::memory_order_relaxed);
  MessageSlot* slots = CcbSlots(ccb);
  for (int i = 0; i < num_slots; i++) {
    slots[i].id = i;
    slots[i].buffer_index = 0;
    slots[i].refs.store(0, std::memory_order_relaxed);
    slots[i].ordinal.store(0, std::memory_order_relaxed);
    slots[i].message_size.store(0, std::memory_order_relaxed);
  }
  BitSetSetAll(CcbFreeWords(ccb), static_cast<size_t>(num_slots));
  for (int s = 0; s < kDaveOsMaxSlotOwners; s++) {
    BitSetInit(CcbAvailableWords(ccb, s), static_cast<size_t>(num_slots));
  }
}

}  // namespace subspace
