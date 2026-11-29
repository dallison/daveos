#pragma once

/*
 * Shared Subspace data-plane helpers for kernel and userland.
 *
 * Mem must provide:
 *   void* ptr(size_t offset, size_t len);  // nullptr if unavailable
 *   bool write(size_t offset, const void* src, size_t len);
 *   bool read(size_t offset, void* dst, size_t len);
 *
 * Flat mmap Mem uses base+offset; kernel SHM Mem uses shm_kptr/kwrite/kread.
 */

#include "subspace/checksum.h"
#include "subspace/shm_layout.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace subspace {
namespace ops {

inline ChannelControlBlock* header(auto& mem) {
  return static_cast<ChannelControlBlock*>(
      mem.ptr(0, sizeof(ChannelControlBlock)));
}

inline std::atomic<uint64_t>* word(auto& mem, size_t offset) {
  return static_cast<std::atomic<uint64_t>*>(
      mem.ptr(offset, sizeof(uint64_t)));
}

inline size_t slot_field(int slot_id, size_t field) {
  return SlotsOffset() + sizeof(MessageSlot) * static_cast<size_t>(slot_id) +
         field;
}

inline bool bitset_clear_was_set(auto& mem, size_t bits_off, size_t bit) {
  auto* atom = word(mem, bits_off + (bit / 64) * sizeof(uint64_t));
  if (atom == nullptr) {
    return false;
  }
  uint64_t mask = uint64_t{1} << (bit % 64);
  uint64_t old = atom->fetch_and(~mask, std::memory_order_acquire);
  return (old & mask) != 0;
}

inline void bitset_set(auto& mem, size_t bits_off, size_t bit) {
  auto* atom = word(mem, bits_off + (bit / 64) * sizeof(uint64_t));
  if (atom == nullptr) {
    return;
  }
  atom->fetch_or(uint64_t{1} << (bit % 64), std::memory_order_release);
}

inline int bitset_find_first(auto& mem, size_t bits_off, size_t nbits) {
  size_t nw = BitsToWords(nbits);
  for (size_t i = 0; i < nw; i++) {
    auto* atom = word(mem, bits_off + i * sizeof(uint64_t));
    if (atom == nullptr) {
      return -1;
    }
    uint64_t w = atom->load(std::memory_order_acquire);
    if (w == 0) {
      continue;
    }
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

struct ClaimResult {
  bool ok = false;
  int slot_id = -1;
  int buffer_index = -1;
  void* payload = nullptr; /* writable SHM; nullptr if not contiguous */
  size_t capacity = 0;
  const char* error = nullptr;
};

struct PublishResult {
  uint64_t ordinal = 0;
  bool ok = false;
  int retired_slot_id = -1; /* set when published with no subscribers (drop) */
  const char* error = nullptr;
};

struct TakenMessage {
  bool ok = false;
  int slot_id = -1;
  int buffer_index = -1;
  void* payload = nullptr; /* SHM pointer; nullptr if not contiguous */
  size_t length = 0;
  uint64_t ordinal = 0;
  bool checksum_error = false;
  const char* error = nullptr;
};

struct ReleaseResult {
  bool ok = false;
  bool retired = false;
  int retired_slot_id = -1;
  const char* error = nullptr;
};

struct ReadResult {
  size_t length = 0;
  bool ok = false;
  bool retired = false; /* last ref released; caller may wake reliable pubs */
  int retired_slot_id = -1;
  bool checksum_error = false;
  const char* error = nullptr;
};

/*
 * |buffer_index| / |buffer_slot_size| select which arena receives the
 * payload (newest after a resize). Stride uses |buffer_slot_size|.
 *
 * |reliable|: never take a slot while active_subscribers==0. Returns
 * "no subscribers" immediately — callers wait on the publisher poll fd.
 * |wait_for_slot| is only for a full ring.
 *
 * On success the slot is leased to the publisher (not on the free list).
 * Fill |payload| (or write via Mem) then |commit_slot|, or |abandon_slot|.
 */
template <class Mem, class WaitFn>
ClaimResult claim_slot(Mem& ccb_mem, Mem& buf_mem, int buffer_index,
                       int64_t buffer_slot_size, size_t want_capacity,
                       bool reliable, WaitFn&& wait_for_slot) {
  ClaimResult out;
  ChannelControlBlock* hdr = header(ccb_mem);
  if (hdr == nullptr) {
    out.error = "bad ccb";
    return out;
  }
  if (buffer_index < 0 || buffer_index >= kDaveOsMaxBuffers) {
    out.error = "bad buffer index";
    return out;
  }
  if (want_capacity > static_cast<size_t>(buffer_slot_size)) {
    out.error = "message too large";
    return out;
  }
  const int num_slots = hdr->num_slots;
  const size_t free_off = FreeBitsOffset(num_slots);
  int slot_id = -1;
  for (;;) {
    if (reliable &&
        hdr->active_subscribers.load(std::memory_order_acquire) == 0) {
      out.error = "no subscribers";
      return out;
    }

    slot_id = -1;
    for (int attempt = 0; attempt < num_slots; attempt++) {
      int cand =
          bitset_find_first(ccb_mem, free_off, static_cast<size_t>(num_slots));
      if (cand < 0) {
        break;
      }
      if (bitset_clear_was_set(ccb_mem, free_off, static_cast<size_t>(cand))) {
        slot_id = cand;
        break;
      }
    }
    if (slot_id < 0) {
      if (!wait_for_slot()) {
        out.error = "no free slots";
        return out;
      }
      continue;
    }

    uint64_t active =
        hdr->active_subscribers.load(std::memory_order_acquire);
    if (reliable && active == 0) {
      bitset_set(ccb_mem, free_off, static_cast<size_t>(slot_id));
      out.error = "no subscribers";
      return out;
    }
    break;
  }

  int32_t* bix = static_cast<int32_t*>(
      ccb_mem.ptr(slot_field(slot_id, offsetof(MessageSlot, buffer_index)),
                  sizeof(int32_t)));
  if (bix == nullptr) {
    bitset_set(ccb_mem, free_off, static_cast<size_t>(slot_id));
    out.error = "slot map failed";
    return out;
  }
  *bix = buffer_index;

  const size_t stride = SlotStride(buffer_slot_size);
  const size_t payload_off =
      stride * static_cast<size_t>(slot_id) + kMessagePrefixSize;
  const size_t capacity = static_cast<size_t>(buffer_slot_size);
  out.payload = buf_mem.ptr(payload_off, capacity);
  out.ok = true;
  out.slot_id = slot_id;
  out.buffer_index = buffer_index;
  out.capacity = capacity;
  (void)want_capacity;
  return out;
}

/*
 * Split layout: |prefix_mem| holds MessagePrefix[num_slots]; |payload_mem|
 * holds payload[num_slots] (or pass a null payload Mem and supply the pointer
 * via |external_payload| / |external_capacity| after claim).
 */
template <class Mem, class WaitFn>
ClaimResult claim_slot_split(Mem& ccb_mem, Mem& prefix_mem, Mem& payload_mem,
                             int buffer_index, int64_t buffer_slot_size,
                             size_t want_capacity, bool reliable,
                             WaitFn&& wait_for_slot,
                             void* external_payload = nullptr,
                             size_t external_capacity = 0) {
  ClaimResult out;
  ChannelControlBlock* hdr = header(ccb_mem);
  if (hdr == nullptr) {
    out.error = "bad ccb";
    return out;
  }
  if (buffer_index < 0 || buffer_index >= kDaveOsMaxBuffers) {
    out.error = "bad buffer index";
    return out;
  }
  const size_t capacity =
      external_payload != nullptr
          ? external_capacity
          : static_cast<size_t>(AlignedSlotSize(buffer_slot_size));
  if (want_capacity > capacity) {
    out.error = "message too large";
    return out;
  }
  const int num_slots = hdr->num_slots;
  const size_t free_off = FreeBitsOffset(num_slots);
  int slot_id = -1;
  for (;;) {
    if (reliable &&
        hdr->active_subscribers.load(std::memory_order_acquire) == 0) {
      out.error = "no subscribers";
      return out;
    }
    slot_id = -1;
    for (int attempt = 0; attempt < num_slots; attempt++) {
      int cand =
          bitset_find_first(ccb_mem, free_off, static_cast<size_t>(num_slots));
      if (cand < 0) {
        break;
      }
      if (bitset_clear_was_set(ccb_mem, free_off, static_cast<size_t>(cand))) {
        slot_id = cand;
        break;
      }
    }
    if (slot_id < 0) {
      if (!wait_for_slot()) {
        out.error = "no free slots";
        return out;
      }
      continue;
    }
    if (reliable &&
        hdr->active_subscribers.load(std::memory_order_acquire) == 0) {
      bitset_set(ccb_mem, free_off, static_cast<size_t>(slot_id));
      out.error = "no subscribers";
      return out;
    }
    break;
  }
  int32_t* bix = static_cast<int32_t*>(
      ccb_mem.ptr(slot_field(slot_id, offsetof(MessageSlot, buffer_index)),
                  sizeof(int32_t)));
  if (bix == nullptr) {
    bitset_set(ccb_mem, free_off, static_cast<size_t>(slot_id));
    out.error = "slot map failed";
    return out;
  }
  *bix = buffer_index;
  (void)prefix_mem;
  if (external_payload != nullptr) {
    out.payload = external_payload;
    out.capacity = external_capacity;
  } else {
    const size_t payload_off = SplitPayloadOffset(buffer_slot_size, slot_id);
    out.payload = payload_mem.ptr(payload_off, capacity);
    out.capacity = capacity;
  }
  out.ok = true;
  out.slot_id = slot_id;
  out.buffer_index = buffer_index;
  (void)want_capacity;
  return out;
}

/*
 * Claim a specific free slot (exact-slot reclaim after retirement).
 * Returns ok=false with error "slot unavailable" when the slot is not free
 * or reliable rules reject it — not a hard failure for the caller.
 */
template <class Mem>
ClaimResult claim_specific_slot(Mem& ccb_mem, Mem& buf_mem, int buffer_index,
                                int64_t buffer_slot_size, int slot_id,
                                size_t want_capacity, bool reliable) {
  ClaimResult out;
  ChannelControlBlock* hdr = header(ccb_mem);
  if (hdr == nullptr) {
    out.error = "bad ccb";
    return out;
  }
  if (buffer_index < 0 || buffer_index >= kDaveOsMaxBuffers) {
    out.error = "bad buffer index";
    return out;
  }
  if (slot_id < 0 || slot_id >= hdr->num_slots) {
    out.error = "bad slot";
    return out;
  }
  if (want_capacity > static_cast<size_t>(buffer_slot_size)) {
    out.error = "message too large";
    return out;
  }
  if (reliable &&
      hdr->active_subscribers.load(std::memory_order_acquire) == 0) {
    out.error = "no subscribers";
    return out;
  }
  const size_t free_off = FreeBitsOffset(hdr->num_slots);
  if (!bitset_clear_was_set(ccb_mem, free_off, static_cast<size_t>(slot_id))) {
    out.error = "slot unavailable";
    return out;
  }
  if (reliable &&
      hdr->active_subscribers.load(std::memory_order_acquire) == 0) {
    bitset_set(ccb_mem, free_off, static_cast<size_t>(slot_id));
    out.error = "no subscribers";
    return out;
  }
  int32_t* bix = static_cast<int32_t*>(
      ccb_mem.ptr(slot_field(slot_id, offsetof(MessageSlot, buffer_index)),
                  sizeof(int32_t)));
  if (bix == nullptr) {
    bitset_set(ccb_mem, free_off, static_cast<size_t>(slot_id));
    out.error = "slot map failed";
    return out;
  }
  *bix = buffer_index;

  const size_t stride = SlotStride(buffer_slot_size);
  const size_t payload_off =
      stride * static_cast<size_t>(slot_id) + kMessagePrefixSize;
  const size_t capacity = static_cast<size_t>(buffer_slot_size);
  out.payload = buf_mem.ptr(payload_off, capacity);
  out.ok = true;
  out.slot_id = slot_id;
  out.buffer_index = buffer_index;
  out.capacity = capacity;
  (void)want_capacity;
  return out;
}

template <class Mem>
void abandon_slot(Mem& ccb_mem, int slot_id) {
  ChannelControlBlock* hdr = header(ccb_mem);
  if (hdr == nullptr || slot_id < 0 || slot_id >= hdr->num_slots) {
    return;
  }
  bitset_set(ccb_mem, FreeBitsOffset(hdr->num_slots),
             static_cast<size_t>(slot_id));
}

/*
 * Finalize a claimed slot whose payload bytes [0,len) are already written.
 * |payload| may be null; checksum then uses Mem::read into a stack buffer
 * only when checksum_size >= 4 and len is small enough — otherwise require
 * a contiguous ptr (userland mmap always provides one).
 */
template <class Mem, class WakeFn>
PublishResult commit_slot_ex(Mem& ccb_mem, Mem& contig_mem, Mem& prefix_mem,
                             bool split, int buffer_index,
                             int64_t buffer_slot_size, int slot_id, size_t len,
                             const void* payload, int32_t checksum_size,
                             WakeFn&& wake_subscribers) {
  PublishResult out;
  ChannelControlBlock* hdr = header(ccb_mem);
  if (hdr == nullptr) {
    out.error = "bad ccb";
    return out;
  }
  if (slot_id < 0 || slot_id >= hdr->num_slots) {
    out.error = "bad slot";
    return out;
  }
  if (len > static_cast<size_t>(buffer_slot_size)) {
    out.error = "message too large";
    return out;
  }

  auto* refs = word(ccb_mem, slot_field(slot_id, offsetof(MessageSlot, refs)));
  auto* ordinal_a =
      word(ccb_mem, slot_field(slot_id, offsetof(MessageSlot, ordinal)));
  auto* msize_a =
      word(ccb_mem, slot_field(slot_id, offsetof(MessageSlot, message_size)));
  int32_t* bix = static_cast<int32_t*>(
      ccb_mem.ptr(slot_field(slot_id, offsetof(MessageSlot, buffer_index)),
                  sizeof(int32_t)));
  if (refs == nullptr || ordinal_a == nullptr || msize_a == nullptr ||
      bix == nullptr) {
    out.error = "slot map failed";
    return out;
  }
  *bix = buffer_index;

  const size_t prefix_off =
      split ? SplitPrefixOffset(slot_id)
            : SlotStride(buffer_slot_size) * static_cast<size_t>(slot_id);
  Mem& pmem = split ? prefix_mem : contig_mem;

  const void* checksum_src = payload;
  uint8_t scratch[256];
  if (checksum_size >= 4 && checksum_src == nullptr && len > 0) {
    if (len > sizeof(scratch) || split) {
      out.error = "checksum needs contiguous payload";
      return out;
    }
    const size_t payload_off = prefix_off + kMessagePrefixSize;
    if (!contig_mem.read(payload_off, scratch, len)) {
      out.error = "payload read failed";
      return out;
    }
    checksum_src = scratch;
  }

  uint64_t ordinal =
      hdr->next_ordinal.fetch_add(1, std::memory_order_relaxed);
  ordinal_a->store(ordinal, std::memory_order_relaxed);
  msize_a->store(len, std::memory_order_relaxed);

  const int num_slots = hdr->num_slots;
  const size_t free_off = FreeBitsOffset(num_slots);
  uint64_t active =
      hdr->active_subscribers.load(std::memory_order_acquire);
  int pending = 0;
  for (int s = 0; s < kDaveOsMaxSlotOwners; s++) {
    if ((active >> s) & 1) {
      pending++;
      bitset_set(ccb_mem, AvailableBitsOffset(num_slots, s),
                 static_cast<size_t>(slot_id));
    }
  }

  MessagePrefix prefix{};
  prefix.slot_id = slot_id;
  prefix.message_size = len;
  prefix.ordinal = ordinal;
  prefix.vchan_id = -1;
  if (checksum_size >= 4) {
    set_message_checksum(&prefix, checksum_src, len, checksum_size, 0);
  }
  if (!pmem.write(prefix_off, &prefix, sizeof(prefix))) {
    bitset_set(ccb_mem, free_off, static_cast<size_t>(slot_id));
    out.error = "prefix write failed";
    return out;
  }

  hdr->total_messages.fetch_add(1, std::memory_order_relaxed);
  hdr->total_bytes.fetch_add(len, std::memory_order_relaxed);

  if (pending == 0) {
    refs->store(0, std::memory_order_release);
    bitset_set(ccb_mem, free_off, static_cast<size_t>(slot_id));
    hdr->total_drops.fetch_add(1, std::memory_order_relaxed);
    out.retired_slot_id = slot_id;
  } else {
    refs->store(static_cast<uint64_t>(pending), std::memory_order_release);
    wake_subscribers();
  }
  out.ok = true;
  out.ordinal = ordinal;
  return out;
}


template <class Mem, class WakeFn>
PublishResult commit_slot(Mem& ccb_mem, Mem& buf_mem, int buffer_index,
                          int64_t buffer_slot_size, int slot_id, size_t len,
                          const void* payload, int32_t checksum_size,
                          WakeFn&& wake_subscribers) {
  return commit_slot_ex(ccb_mem, buf_mem, /*prefix_mem=*/buf_mem,
                        /*split=*/false, buffer_index, buffer_slot_size,
                        slot_id, len, payload, checksum_size, wake_subscribers);
}

template <class Mem, class WakeFn>
PublishResult commit_slot_split(Mem& ccb_mem, Mem& prefix_mem, int buffer_index,
                                int64_t buffer_slot_size, int slot_id,
                                size_t len, const void* payload,
                                int32_t checksum_size,
                                WakeFn&& wake_subscribers) {
  Mem unused{};
  return commit_slot_ex(ccb_mem, unused, prefix_mem, /*split=*/true,
                        buffer_index, buffer_slot_size, slot_id, len, payload,
                        checksum_size, wake_subscribers);
}

/*
 * Copy path: claim, write payload, commit. Same semantics as before.
 */
template <class Mem, class WaitFn, class WakeFn>
PublishResult publish(Mem& ccb_mem, Mem& buf_mem, int buffer_index,
                      int64_t buffer_slot_size, const void* data, size_t len,
                      bool reliable, int32_t checksum_size,
                      WaitFn&& wait_for_slot, WakeFn&& wake_subscribers) {
  PublishResult out;
  if (data == nullptr && len != 0) {
    out.error = "bad ccb";
    return out;
  }
  ClaimResult claim =
      claim_slot(ccb_mem, buf_mem, buffer_index, buffer_slot_size, len,
                 reliable, wait_for_slot);
  if (!claim.ok) {
    out.error = claim.error;
    return out;
  }
  const size_t stride = SlotStride(buffer_slot_size);
  const size_t payload_off =
      stride * static_cast<size_t>(claim.slot_id) + kMessagePrefixSize;
  if (len > 0 && !buf_mem.write(payload_off, data, len)) {
    abandon_slot(ccb_mem, claim.slot_id);
    out.error = "payload write failed";
    return out;
  }
  const void* checksum_src =
      claim.payload != nullptr ? claim.payload : data;
  return commit_slot(ccb_mem, buf_mem, buffer_index, buffer_slot_size,
                     claim.slot_id, len, checksum_src, checksum_size,
                     wake_subscribers);
}

template <class Mem>
ReleaseResult release_slot(Mem& ccb_mem, int slot_id) {
  ReleaseResult r;
  ChannelControlBlock* hdr = header(ccb_mem);
  if (hdr == nullptr) {
    r.error = "bad ccb";
    return r;
  }
  if (slot_id < 0 || slot_id >= hdr->num_slots) {
    r.error = "bad slot";
    return r;
  }
  auto* refs = word(ccb_mem, slot_field(slot_id, offsetof(MessageSlot, refs)));
  if (refs == nullptr) {
    r.error = "slot map failed";
    return r;
  }
  uint64_t left = refs->fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (left == 0) {
    bitset_set(ccb_mem, FreeBitsOffset(hdr->num_slots),
               static_cast<size_t>(slot_id));
    r.retired = true;
    r.retired_slot_id = slot_id;
  }
  r.ok = true;
  return r;
}

/*
 * Take the next available message without releasing the subscriber ref.
 * Caller must |release_slot| (or use |read_next| which copies then releases).
 * If the buffer is not mapped yet, the available bit is restored.
 */
template <class Mem, class PickFn, class WaitFn>
TakenMessage take_next(Mem& ccb_mem, PickFn&& pick_buffer, int sub_id,
                       WaitFn&& wait_for_message) {
  TakenMessage r;
  if (sub_id < 0 || sub_id >= kDaveOsMaxSlotOwners) {
    r.error = "bad args";
    return r;
  }
  ChannelControlBlock* hdr = header(ccb_mem);
  if (hdr == nullptr) {
    r.error = "bad ccb";
    return r;
  }
  const int num_slots = hdr->num_slots;
  const size_t avail_off = AvailableBitsOffset(num_slots, sub_id);

  for (;;) {
    int slot_id =
        bitset_find_first(ccb_mem, avail_off, static_cast<size_t>(num_slots));
    if (slot_id >= 0 && bitset_clear_was_set(ccb_mem, avail_off,
                                             static_cast<size_t>(slot_id))) {
      auto* msize_a = word(
          ccb_mem, slot_field(slot_id, offsetof(MessageSlot, message_size)));
      auto* ordinal_a =
          word(ccb_mem, slot_field(slot_id, offsetof(MessageSlot, ordinal)));
      int32_t* bix = static_cast<int32_t*>(
          ccb_mem.ptr(slot_field(slot_id, offsetof(MessageSlot, buffer_index)),
                      sizeof(int32_t)));
      if (msize_a == nullptr || ordinal_a == nullptr || bix == nullptr) {
        (void)release_slot(ccb_mem, slot_id);
        r.error = "slot map failed";
        return r;
      }
      int buf_index = *bix;
      int64_t buf_slot_size = 0;
      Mem buf_mem{};
      if (!pick_buffer(buf_index, &buf_slot_size, &buf_mem) ||
          buf_slot_size < 0) {
        bitset_set(ccb_mem, avail_off, static_cast<size_t>(slot_id));
        r.error = "buffer not mapped";
        return r;
      }
      size_t len =
          static_cast<size_t>(msize_a->load(std::memory_order_acquire));
      const size_t stride = SlotStride(buf_slot_size);
      const size_t prefix_off = stride * static_cast<size_t>(slot_id);
      const size_t payload_off = prefix_off + kMessagePrefixSize;
      MessagePrefix prefix{};
      if (!buf_mem.read(prefix_off, &prefix, sizeof(prefix))) {
        (void)release_slot(ccb_mem, slot_id);
        r.error = "prefix read failed";
        return r;
      }
      void* payload =
          len == 0 ? nullptr : buf_mem.ptr(payload_off, len);
      if (prefix.HasChecksum()) {
        if (payload == nullptr && len > 0) {
          r.checksum_error = true;
          r.error = "checksum requires contiguous payload";
        } else if (len > 0 && !message_checksum_ok(prefix, payload, len)) {
          r.checksum_error = true;
          r.error = "checksum mismatch";
        }
      }
      /* Hand the slot to the caller (including checksum failures). */
      r.slot_id = slot_id;
      r.buffer_index = buf_index;
      r.payload = payload;
      r.length = len;
      r.ordinal = ordinal_a->load(std::memory_order_relaxed);
      if (r.checksum_error) {
        return r;
      }
      r.ok = true;
      return r;
    }
    if (!wait_for_message()) {
      r.error = "no message";
      return r;
    }
  }
}

/*
 * Split take: |pick_prefix(buf_index, &mem)| maps the prefix arena;
 * |pick_payload(buf_index, slot_id, &capacity, &ptr)| resolves the payload.
 */
template <class Mem, class PickPrefixFn, class PickPayloadFn, class WaitFn>
TakenMessage take_next_split(Mem& ccb_mem, PickPrefixFn&& pick_prefix,
                             PickPayloadFn&& pick_payload, int sub_id,
                             WaitFn&& wait_for_message) {
  TakenMessage r;
  if (sub_id < 0 || sub_id >= kDaveOsMaxSlotOwners) {
    r.error = "bad args";
    return r;
  }
  ChannelControlBlock* hdr = header(ccb_mem);
  if (hdr == nullptr) {
    r.error = "bad ccb";
    return r;
  }
  const int num_slots = hdr->num_slots;
  const size_t avail_off = AvailableBitsOffset(num_slots, sub_id);

  for (;;) {
    int slot_id =
        bitset_find_first(ccb_mem, avail_off, static_cast<size_t>(num_slots));
    if (slot_id >= 0 && bitset_clear_was_set(ccb_mem, avail_off,
                                             static_cast<size_t>(slot_id))) {
      auto* msize_a = word(
          ccb_mem, slot_field(slot_id, offsetof(MessageSlot, message_size)));
      auto* ordinal_a =
          word(ccb_mem, slot_field(slot_id, offsetof(MessageSlot, ordinal)));
      int32_t* bix = static_cast<int32_t*>(
          ccb_mem.ptr(slot_field(slot_id, offsetof(MessageSlot, buffer_index)),
                      sizeof(int32_t)));
      if (msize_a == nullptr || ordinal_a == nullptr || bix == nullptr) {
        (void)release_slot(ccb_mem, slot_id);
        r.error = "slot map failed";
        return r;
      }
      int buf_index = *bix;
      Mem prefix_mem{};
      if (!pick_prefix(buf_index, &prefix_mem)) {
        bitset_set(ccb_mem, avail_off, static_cast<size_t>(slot_id));
        r.error = "prefix not mapped";
        return r;
      }
      size_t len =
          static_cast<size_t>(msize_a->load(std::memory_order_acquire));
      MessagePrefix prefix{};
      if (!prefix_mem.read(SplitPrefixOffset(slot_id), &prefix,
                           sizeof(prefix))) {
        (void)release_slot(ccb_mem, slot_id);
        r.error = "prefix read failed";
        return r;
      }
      size_t capacity = 0;
      void* payload = nullptr;
      if (!pick_payload(buf_index, slot_id, &capacity, &payload)) {
        bitset_set(ccb_mem, avail_off, static_cast<size_t>(slot_id));
        r.error = "payload not mapped";
        return r;
      }
      if (prefix.HasChecksum()) {
        if (payload == nullptr && len > 0) {
          r.checksum_error = true;
          r.error = "checksum requires contiguous payload";
        } else if (len > 0 && !message_checksum_ok(prefix, payload, len)) {
          r.checksum_error = true;
          r.error = "checksum mismatch";
        }
      }
      r.slot_id = slot_id;
      r.buffer_index = buf_index;
      r.payload = payload;
      r.length = len;
      r.ordinal = ordinal_a->load(std::memory_order_relaxed);
      if (r.checksum_error) {
        return r;
      }
      r.ok = true;
      return r;
    }
    if (!wait_for_message()) {
      r.error = "no message";
      return r;
    }
  }
}

/*
 * |pick_buffer(buffer_index, &slot_size, &mem)| returns a Mem for that arena.
 */
template <class Mem, class PickFn, class WaitFn>
ReadResult read_next(Mem& ccb_mem, PickFn&& pick_buffer, int sub_id, void* out,
                     size_t cap, WaitFn&& wait_for_message) {
  ReadResult r;
  if (out == nullptr) {
    r.error = "bad args";
    return r;
  }
  TakenMessage t =
      take_next(ccb_mem, pick_buffer, sub_id, wait_for_message);
  if (t.slot_id < 0 && !t.ok) {
    r.error = t.error;
    r.checksum_error = t.checksum_error;
    return r;
  }
  /* Always release the taken slot, including checksum failures. */
  size_t copy = t.length > cap ? cap : t.length;
  if (t.ok || t.checksum_error) {
    if (t.payload != nullptr) {
      std::memcpy(out, t.payload, copy);
    } else if (copy > 0) {
      int64_t buf_slot_size = 0;
      Mem buf_mem{};
      if (!pick_buffer(t.buffer_index, &buf_slot_size, &buf_mem)) {
        ReleaseResult rel = release_slot(ccb_mem, t.slot_id);
        r.retired = rel.retired;
        r.retired_slot_id = rel.retired_slot_id;
        r.error = "buffer not mapped";
        return r;
      }
      const size_t stride = SlotStride(buf_slot_size);
      const size_t payload_off =
          stride * static_cast<size_t>(t.slot_id) + kMessagePrefixSize;
      if (!buf_mem.read(payload_off, out, copy)) {
        ReleaseResult rel = release_slot(ccb_mem, t.slot_id);
        r.retired = rel.retired;
        r.retired_slot_id = rel.retired_slot_id;
        r.error = "payload read failed";
        return r;
      }
    }
  }
  ReleaseResult rel = release_slot(ccb_mem, t.slot_id);
  r.retired = rel.retired;
  r.retired_slot_id = rel.retired_slot_id;
  if (t.checksum_error) {
    r.checksum_error = true;
    r.error = t.error;
    return r;
  }
  if (!t.ok) {
    r.error = t.error;
    return r;
  }
  r.ok = true;
  r.length = t.length;
  return r;
}

/* Contiguous mmap / scratch view. */
struct FlatMem {
  uint8_t* base = nullptr;
  size_t size = 0;

  void* ptr(size_t offset, size_t len) const {
    if (base == nullptr || offset > size || len > size - offset) {
      return nullptr;
    }
    return base + offset;
  }
  bool write(size_t offset, const void* src, size_t len) const {
    void* p = ptr(offset, len);
    if (p == nullptr || src == nullptr) {
      return false;
    }
    std::memcpy(p, src, len);
    return true;
  }
  bool read(size_t offset, void* dst, size_t len) const {
    void* p = ptr(offset, len);
    if (p == nullptr || dst == nullptr) {
      return false;
    }
    std::memcpy(dst, p, len);
    return true;
  }
};

}  // namespace ops
}  // namespace subspace
