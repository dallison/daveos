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

struct PublishResult {
  uint64_t ordinal = 0;
  bool ok = false;
  int retired_slot_id = -1; /* set when published with no subscribers (drop) */
  const char* error = nullptr;
};

/*
 * Claim a free slot, write payload+prefix, mark available for active
 * subscribers. On success |wake_subscribers| is invoked when pending > 0.
 * If no free slot and |wait_for_slot| returns true, retry; if it returns
 * false, fail with "no free slots".
 */
/*
 * |buffer_index| / |buffer_slot_size| select which arena receives the
 * payload (newest after a resize). Stride uses |buffer_slot_size|, which may
 * be smaller than ccb->slot_size for older arenas still holding in-flight
 * messages — callers pass the size that buffer was created with.
 */
/*
 * |reliable|: never take a slot while active_subscribers==0 (otherwise the
 * publisher could fill the ring before any subscriber attaches and those
 * messages would be lost). Returns "no subscribers" immediately in that case
 * — callers wait on the publisher poll fd (woken when a subscriber attaches)
 * and retry. |wait_for_slot| is only for a full ring.
 */
template <class Mem, class WaitFn, class WakeFn>
PublishResult publish(Mem& ccb_mem, Mem& buf_mem, int buffer_index,
                      int64_t buffer_slot_size, const void* data, size_t len,
                      bool reliable, int32_t checksum_size,
                      WaitFn&& wait_for_slot, WakeFn&& wake_subscribers) {
  PublishResult out;
  ChannelControlBlock* hdr = header(ccb_mem);
  if (hdr == nullptr || data == nullptr) {
    out.error = "bad ccb";
    return out;
  }
  if (buffer_index < 0 || buffer_index >= kDaveOsMaxBuffers) {
    out.error = "bad buffer index";
    return out;
  }
  if (len > static_cast<size_t>(buffer_slot_size)) {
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

    /* Race with last subscriber leaving: put the slot back and retry. */
    uint64_t active =
        hdr->active_subscribers.load(std::memory_order_acquire);
    if (reliable && active == 0) {
      bitset_set(ccb_mem, free_off, static_cast<size_t>(slot_id));
      out.error = "no subscribers";
      return out;
    }
    break;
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
    bitset_set(ccb_mem, free_off, static_cast<size_t>(slot_id));
    out.error = "slot map failed";
    return out;
  }

  const size_t stride = SlotStride(buffer_slot_size);
  const size_t payload_off =
      stride * static_cast<size_t>(slot_id) + kMessagePrefixSize;
  if (!buf_mem.write(payload_off, data, len)) {
    bitset_set(ccb_mem, free_off, static_cast<size_t>(slot_id));
    out.error = "payload write failed";
    return out;
  }

  uint64_t ordinal =
      hdr->next_ordinal.fetch_add(1, std::memory_order_relaxed);
  ordinal_a->store(ordinal, std::memory_order_relaxed);
  msize_a->store(len, std::memory_order_relaxed);
  *bix = buffer_index;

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
    set_message_checksum(&prefix, data, len, checksum_size, 0);
  }
  const size_t prefix_off = stride * static_cast<size_t>(slot_id);
  if (!buf_mem.write(prefix_off, &prefix, sizeof(prefix))) {
    bitset_set(ccb_mem, free_off, static_cast<size_t>(slot_id));
    out.error = "prefix write failed";
    return out;
  }

  hdr->total_messages.fetch_add(1, std::memory_order_relaxed);
  hdr->total_bytes.fetch_add(len, std::memory_order_relaxed);

  if (pending == 0) {
    /* Unreliable with no subscribers: retire immediately (drop). */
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

struct ReadResult {
  size_t length = 0;
  bool ok = false;
  bool retired = false; /* last ref released; caller may wake reliable pubs */
  int retired_slot_id = -1;
  bool checksum_error = false;
  const char* error = nullptr;
};

/*
 * |pick_buffer(buffer_index, &slot_size)| returns a Mem for that arena and
 * the slot_size it was created with (for stride). Returns false if the
 * buffer is not mapped yet (caller should refresh buffers and retry).
 */
template <class Mem, class PickFn, class WaitFn>
ReadResult read_next(Mem& ccb_mem, PickFn&& pick_buffer, int sub_id, void* out,
                     size_t cap, WaitFn&& wait_for_message) {
  ReadResult r;
  if (out == nullptr || sub_id < 0 || sub_id >= kDaveOsMaxSlotOwners) {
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
  const size_t free_off = FreeBitsOffset(num_slots);

  for (;;) {
    int slot_id =
        bitset_find_first(ccb_mem, avail_off, static_cast<size_t>(num_slots));
    if (slot_id >= 0 && bitset_clear_was_set(ccb_mem, avail_off,
                                             static_cast<size_t>(slot_id))) {
      auto* refs =
          word(ccb_mem, slot_field(slot_id, offsetof(MessageSlot, refs)));
      auto* msize_a = word(
          ccb_mem, slot_field(slot_id, offsetof(MessageSlot, message_size)));
      int32_t* bix = static_cast<int32_t*>(
          ccb_mem.ptr(slot_field(slot_id, offsetof(MessageSlot, buffer_index)),
                      sizeof(int32_t)));
      if (refs == nullptr || msize_a == nullptr || bix == nullptr) {
        r.error = "slot map failed";
        return r;
      }
      int buf_index = *bix;
      int64_t buf_slot_size = 0;
      Mem buf_mem{};
      if (!pick_buffer(buf_index, &buf_slot_size, &buf_mem) ||
          buf_slot_size < 0) {
        /* Put the slot back so a remapped reader can claim it. */
        bitset_set(ccb_mem, avail_off, static_cast<size_t>(slot_id));
        r.error = "buffer not mapped";
        return r;
      }
      size_t len =
          static_cast<size_t>(msize_a->load(std::memory_order_acquire));
      size_t copy = len > cap ? cap : len;
      const size_t stride = SlotStride(buf_slot_size);
      const size_t prefix_off = stride * static_cast<size_t>(slot_id);
      const size_t payload_off = prefix_off + kMessagePrefixSize;
      MessagePrefix prefix{};
      if (!buf_mem.read(prefix_off, &prefix, sizeof(prefix))) {
        r.error = "prefix read failed";
        return r;
      }
      if (!buf_mem.read(payload_off, out, copy)) {
        r.error = "payload read failed";
        return r;
      }
      if (prefix.HasChecksum()) {
        if (copy != len) {
          r.checksum_error = true;
          r.error = "checksum requires full message";
        } else if (!message_checksum_ok(prefix, out, len)) {
          r.checksum_error = true;
          r.error = "checksum mismatch";
        }
      }
      uint64_t left = refs->fetch_sub(1, std::memory_order_acq_rel) - 1;
      if (left == 0) {
        bitset_set(ccb_mem, free_off, static_cast<size_t>(slot_id));
        r.retired = true;
        r.retired_slot_id = slot_id;
      }
      if (r.checksum_error) {
        return r;
      }
      r.ok = true;
      r.length = len;
      return r;
    }
    if (!wait_for_message()) {
      r.error = "no message";
      return r;
    }
  }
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
