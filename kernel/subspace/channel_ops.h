#pragma once

/*
 * DaveOS Subspace data-plane wrappers around the upstream lock-free
 * protocol (ClaimSlot*, StampSlot/FillPrefix/CommitPublishedSlot,
 * ClaimMessageReference/ReleaseMessageReference).
 *
 * Mem must provide a contiguous CCB via ptr(0, ccb_bytes). Userland mmap
 * and kernel contiguous SHM both satisfy that.
 */

#include "subspace/shm_layout.h"
#include "subspace/checksum.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(DAVEOS_KERNEL)
#include "timer.h"
#else
#include <time.h>
#endif

namespace subspace {
namespace ops {

struct FlatMem {
  uint8_t *base = nullptr;
  size_t size = 0;

  void *ptr(size_t offset, size_t len) const {
    if (base == nullptr || offset > size || len > size - offset) {
      return nullptr;
    }
    return base + offset;
  }
  bool write(size_t offset, const void *src, size_t len) const {
    void *p = ptr(offset, len);
    if (p == nullptr || src == nullptr) {
      return false;
    }
    std::memcpy(p, src, len);
    return true;
  }
  bool read(size_t offset, void *dst, size_t len) const {
    void *p = ptr(offset, len);
    if (p == nullptr || dst == nullptr) {
      return false;
    }
    std::memcpy(dst, p, len);
    return true;
  }
};

inline ChannelControlBlock *header(auto &mem) {
  return static_cast<ChannelControlBlock *>(
      mem.ptr(0, sizeof(ChannelControlBlock)));
}

inline ChannelView make_view(auto &mem) {
  ChannelControlBlock *ccb = header(mem);
  if (ccb == nullptr) {
    return ChannelView();
  }
  if (ccb->num_slots < 1) {
    return ChannelView();
  }
  const size_t need = CcbSize(ccb->num_slots);
  if (mem.ptr(0, need) == nullptr) {
    return ChannelView();
  }
  return ChannelView(ccb, ccb->num_slots, /*queue_arena_size=*/0);
}

/* Distinguish make_view failures for callers. */
inline const char *view_error(auto &mem) {
  ChannelControlBlock *ccb = header(mem);
  if (ccb == nullptr) {
    return "ccb header unmapped";
  }
  if (ccb->num_slots < 1) {
    return "ccb num_slots < 1";
  }
  const size_t need = CcbSize(ccb->num_slots);
  if (mem.ptr(0, need) == nullptr) {
    return "ccb mapping shorter than CcbSize";
  }
  return nullptr;
}

struct ClaimResult {
  bool ok = false;
  int slot_id = -1;
  int buffer_index = -1;
  void *payload = nullptr;
  size_t capacity = 0;
  const char *error = nullptr;
};

struct PublishResult {
  uint64_t ordinal = 0;
  bool ok = false;
  int retired_slot_id = -1;
  const char *error = nullptr;
};

struct TakenMessage {
  bool ok = false;
  int slot_id = -1;
  int buffer_index = -1;
  void *payload = nullptr;
  size_t length = 0;
  uint64_t ordinal = 0;
  uint64_t timestamp = 0;
  bool checksum_error = false;
  bool is_activation = false;
  const char *error = nullptr;
};

struct ReadOptions {
  bool reliable = false;
  bool verify_checksum = false;
  bool pass_checksum_errors = false;
  bool pass_activation = false;
  int32_t prefix_size = static_cast<int32_t>(sizeof(MessagePrefix));
};

struct ReleaseResult {
  bool ok = false;
  bool retired = false;
  int retired_slot_id = -1;
  const char *error = nullptr;
};

struct ReadResult {
  size_t length = 0;
  bool ok = false;
  bool retired = false;
  int retired_slot_id = -1;
  bool checksum_error = false;
  const char *error = nullptr;
};

struct BufferHooks : SlotSearchHooks {
  const ChannelView *view = nullptr;
  int buffer_index = 0;
  void *prefix_base = nullptr;
  int32_t prefix_size = static_cast<int32_t>(sizeof(MessagePrefix));
  bool split = false;
  int64_t slot_size = 0;

  void AssignBuffer(MessageSlot *slot) {
    slot->buffer_index.store(static_cast<int16_t>(buffer_index),
                             std::memory_order_relaxed);
  }
  MessagePrefix *Prefix(MessageSlot *slot) {
    if (prefix_base == nullptr || slot == nullptr || view == nullptr) {
      return nullptr;
    }
    const int id = view->SlotIndex(slot);
    if (id < 0) {
      return nullptr;
    }
    if (split) {
      return reinterpret_cast<MessagePrefix *>(
          static_cast<uint8_t *>(prefix_base) +
          SplitPrefixOffset(id, prefix_size));
    }
    return reinterpret_cast<MessagePrefix *>(
        static_cast<uint8_t *>(prefix_base) +
        SlotStride(slot_size, prefix_size) * static_cast<size_t>(id));
  }
  void ForcedReuse(MessageSlot * /*slot*/) {}
};

inline uint64_t now_ns() {
#if defined(DAVEOS_KERNEL)
  return timer.monotonic_ns();
#else
  timespec ts{};
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return 0;
  }
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
         static_cast<uint64_t>(ts.tv_nsec);
#endif
}

inline void *payload_ptr(void *buf_base, int64_t slot_size, int slot_id,
                         bool split, size_t *capacity_out,
                         int32_t prefix_size = 64) {
  if (buf_base == nullptr || slot_id < 0) {
    return nullptr;
  }
  if (split) {
    if (capacity_out != nullptr) {
      *capacity_out = static_cast<size_t>(AlignedSlotSize(slot_size));
    }
    return static_cast<uint8_t *>(buf_base) +
           SplitPayloadOffset(slot_size, slot_id);
  }
  if (capacity_out != nullptr) {
    *capacity_out = static_cast<size_t>(slot_size);
  }
  if (prefix_size < static_cast<int32_t>(kMessagePrefixSize)) {
    prefix_size = static_cast<int32_t>(kMessagePrefixSize);
  }
  return static_cast<uint8_t *>(buf_base) +
         SlotStride(slot_size, prefix_size) * static_cast<size_t>(slot_id) +
         static_cast<size_t>(prefix_size);
}

template <class Mem, class WaitFn>
ClaimResult claim_slot_ex(Mem &ccb_mem, void *prefix_or_buf, void *payload_base,
                          bool split, int buffer_index, int64_t buffer_slot_size,
                          size_t want_capacity, bool reliable, int publisher_id,
                          const ChannelCounters *counters,
                          WaitFn &&wait_for_slot,
                          void *external_payload = nullptr,
                          size_t external_capacity = 0,
                          int32_t prefix_size = 64,
                          bool allow_no_subscribers = false) {
  ClaimResult out;
  ChannelView view = make_view(ccb_mem);
  if (view.Ccb() == nullptr) {
    out.error = view_error(ccb_mem);
    if (out.error == nullptr) {
      out.error = "bad ccb";
    }
    return out;
  }
  if (buffer_index < 0 || buffer_index >= kDaveOsMaxBuffers) {
    out.error = "bad buffer index";
    return out;
  }
  const size_t capacity =
      external_payload != nullptr
          ? external_capacity
          : (split ? static_cast<size_t>(AlignedSlotSize(buffer_slot_size))
                   : static_cast<size_t>(buffer_slot_size));
  if (want_capacity > capacity) {
    out.error = "message too large";
    return out;
  }

  BufferHooks hooks;
  hooks.view = &view;
  hooks.buffer_index = buffer_index;
  hooks.prefix_base = prefix_or_buf;
  hooks.split = split;
  hooks.slot_size = buffer_slot_size;
  hooks.prefix_size = prefix_size;

  SlotSearch search;
  search.owner = publisher_id >= 0 ? publisher_id : 0;
  search.vchan_id = -1;
  search.prefer_retired = !reliable;
  search.reuse_retired = true;

  /* Upstream reliable publishers refuse a slot while the channel has no
   * subscribers: nothing would keep them from taking every slot, and a
   * subscriber that joined later would miss those messages. */
  if (reliable && !allow_no_subscribers &&
      view.NumSubscribers(search.vchan_id) == 0) {
    out.error = "no subscribers";
    return out;
  }

  MessageSlot *slot = nullptr;
  for (;;) {
    if (reliable) {
      ChannelCounters c{};
      if (counters != nullptr) {
        c = *counters;
      }
      slot = ClaimSlotReliable(view, search, c, hooks);
      if (slot == nullptr) {
        if (!wait_for_slot()) {
          out.error = "no free slots";
          return out;
        }
        continue;
      }
    } else {
      slot = ClaimSlotUnreliable(view, search, hooks);
      if (slot == nullptr) {
        if (!wait_for_slot()) {
          out.error = "no free slots";
          return out;
        }
        continue;
      }
    }
    break;
  }

  const int slot_id = view.SlotIndex(slot);
  if (slot_id < 0 || hooks.Prefix(slot) == nullptr) {
    /* Give the slot back the way a cancelled lease does. */
    slot->ordinal.store(0, std::memory_order_relaxed);
    slot->timestamp.store(0, std::memory_order_relaxed);
    slot->refs.store(0, std::memory_order_release);
    slot->pending_subs.ClearAll();
    ForgetMessage(view, slot);
    view.RetiredSlots().Set(slot_id);
    out.error = "prefix map failed";
    return out;
  }

  size_t cap = capacity;
  void *payload = external_payload;
  if (payload == nullptr) {
    payload = payload_ptr(payload_base != nullptr ? payload_base : prefix_or_buf,
                          buffer_slot_size, slot_id, split, &cap, prefix_size);
  }
  out.ok = true;
  out.slot_id = slot_id;
  out.buffer_index = buffer_index;
  out.payload = payload;
  out.capacity = cap;
  (void)want_capacity;
  return out;
}

template <class Mem, class WaitFn>
ClaimResult claim_slot(Mem &ccb_mem, Mem &buf_mem, int buffer_index,
                       int64_t buffer_slot_size, size_t want_capacity,
                       bool reliable, WaitFn &&wait_for_slot,
                       int publisher_id = 0,
                       const ChannelCounters *counters = nullptr,
                       int32_t prefix_size = 64,
                       bool allow_no_subscribers = false) {
  return claim_slot_ex(ccb_mem, buf_mem.ptr(0, 1), buf_mem.ptr(0, 1),
                       /*split=*/false, buffer_index, buffer_slot_size,
                       want_capacity, reliable, publisher_id, counters,
                       wait_for_slot, nullptr, 0, prefix_size,
                       allow_no_subscribers);
}

template <class Mem, class WaitFn>
ClaimResult claim_slot_split(Mem &ccb_mem, Mem &prefix_mem, Mem &payload_mem,
                             int buffer_index, int64_t buffer_slot_size,
                             size_t want_capacity, bool reliable,
                             WaitFn &&wait_for_slot,
                             void *external_payload = nullptr,
                             size_t external_capacity = 0,
                             int publisher_id = 0,
                             const ChannelCounters *counters = nullptr,
                             int32_t prefix_size = 64,
                             bool allow_no_subscribers = false) {
  return claim_slot_ex(
      ccb_mem, prefix_mem.ptr(0, 1), payload_mem.ptr(0, 1), /*split=*/true,
      buffer_index, buffer_slot_size, want_capacity, reliable, publisher_id,
      counters, wait_for_slot, external_payload, external_capacity, prefix_size,
      allow_no_subscribers);
}

template <class Mem>
ClaimResult claim_specific_slot(Mem &ccb_mem, Mem &buf_mem, int buffer_index,
                                int64_t buffer_slot_size, int slot_id,
                                size_t want_capacity, bool reliable,
                                int publisher_id = 0,
                                int32_t prefix_size = 64) {
  ClaimResult out;
  ChannelView view = make_view(ccb_mem);
  if (view.Ccb() == nullptr) {
    out.error = "bad ccb";
    return out;
  }
  if (slot_id < 0 || slot_id >= view.NumSlots()) {
    out.error = "bad slot";
    return out;
  }
  if (want_capacity > static_cast<size_t>(buffer_slot_size)) {
    out.error = "message too large";
    return out;
  }
  (void)reliable;
  MessageSlot *slot = view.Slot(slot_id);
  const uint64_t old_refs = slot->refs.load(std::memory_order_acquire);
  if (!view.RefsShowRetired(slot, old_refs) ||
      !view.RetiredSlots().ClearWasSet(slot_id)) {
    out.error = "slot unavailable";
    return out;
  }
  uint64_t expected = BuildRefsBitField(
      slot->ordinal.load(std::memory_order_relaxed),
      static_cast<int>((old_refs >> kVchanIdShift) & kVchanIdMask),
      PendingCount(old_refs));
  if (!slot->refs.compare_exchange_strong(
          expected, kPubOwned | static_cast<uint64_t>(publisher_id),
          std::memory_order_acquire, std::memory_order_relaxed)) {
    out.error = "slot unavailable";
    return out;
  }
  BufferHooks hooks;
  hooks.view = &view;
  hooks.buffer_index = buffer_index;
  hooks.prefix_base = buf_mem.ptr(0, 1);
  hooks.slot_size = buffer_slot_size;
  hooks.prefix_size = prefix_size;
  ResetClaimedSlot(view, slot, /*vchan_id=*/-1, hooks);
  size_t cap = 0;
  void *payload = payload_ptr(buf_mem.ptr(0, 1), buffer_slot_size, slot_id,
                              false, &cap, prefix_size);
  out.ok = true;
  out.slot_id = slot_id;
  out.buffer_index = buffer_index;
  out.payload = payload;
  out.capacity = cap;
  return out;
}

template <class Mem>
void abandon_slot(Mem &ccb_mem, int slot_id, int publisher_id = 0) {
  ChannelView view = make_view(ccb_mem);
  if (view.Ccb() == nullptr || slot_id < 0 || slot_id >= view.NumSlots()) {
    return;
  }
  MessageSlot *slot = view.Slot(slot_id);
  const uint64_t want = kPubOwned | static_cast<uint64_t>(publisher_id);
  if (slot->refs.load(std::memory_order_acquire) != want &&
      (slot->refs.load(std::memory_order_acquire) & kPubOwned) == 0) {
    return;
  }
  slot->ordinal.store(0, std::memory_order_relaxed);
  slot->timestamp.store(0, std::memory_order_relaxed);
  slot->refs.store(0, std::memory_order_release);
  slot->pending_subs.ClearAll();
  ForgetMessage(view, slot);
  view.RetiredSlots().Set(slot_id);
}

template <class Mem, class WakeFn>
PublishResult commit_slot_ex(Mem &ccb_mem, Mem &contig_mem, Mem &prefix_mem,
                             bool split, int buffer_index,
                             int64_t buffer_slot_size, int slot_id, size_t len,
                             const void *payload, int32_t checksum_size,
                             int32_t metadata_size, int publisher_id,
                             WakeFn &&wake_subscribers,
                             bool is_activation = false,
                             int32_t prefix_size = 64) {
  PublishResult out;
  ChannelView view = make_view(ccb_mem);
  ChannelControlBlock *ccb = view.Ccb();
  if (ccb == nullptr) {
    out.error = "bad ccb";
    return out;
  }
  if (slot_id < 0 || slot_id >= view.NumSlots()) {
    out.error = "bad slot";
    return out;
  }
  if (len > static_cast<size_t>(buffer_slot_size)) {
    out.error = "message too large";
    return out;
  }
  MessageSlot *slot = view.Slot(slot_id);
  slot->buffer_index.store(static_cast<int16_t>(buffer_index),
                           std::memory_order_relaxed);
  slot->message_size.store(len, std::memory_order_relaxed);

  BufferHooks hooks;
  hooks.view = &view;
  hooks.buffer_index = buffer_index;
  hooks.prefix_base =
      split ? prefix_mem.ptr(0, 1) : contig_mem.ptr(0, 1);
  hooks.split = split;
  hooks.slot_size = buffer_slot_size;
  hooks.prefix_size =
      prefix_size > 0 ? prefix_size
                      : ChannelPrefixSize(checksum_size, metadata_size);
  MessagePrefix *prefix = hooks.Prefix(slot);
  if (prefix == nullptr) {
    out.error = "prefix map failed";
    return out;
  }

  StampSlot(ccb, slot, now_ns());
  if (metadata_size < 0) {
    metadata_size = 0;
  }
  FillPrefix(ccb, slot, prefix, checksum_size, metadata_size, is_activation);
  if (checksum_size >= 4) {
    set_message_checksum(prefix, payload, len, checksum_size, metadata_size);
  }

  SubscriberQueuePublishScope publishing(view.QueueIndex(), publisher_id);
  PublishedSlot published = CommitPublishedSlot(
      view, slot, /*vchan_id=*/-1, is_activation, publishing, [](int32_t) {});
  wake_subscribers();
  out.ok = true;
  out.ordinal = published.ordinal;
  if (published.retired) {
    out.retired_slot_id = published.retirement_slot_id;
  }
  (void)buffer_slot_size;
  return out;
}

template <class Mem, class WakeFn>
PublishResult commit_slot(Mem &ccb_mem, Mem &buf_mem, int buffer_index,
                          int64_t buffer_slot_size, int slot_id, size_t len,
                          const void *payload, int32_t checksum_size,
                          int32_t metadata_size, WakeFn &&wake_subscribers,
                          int publisher_id = 0, bool is_activation = false,
                          int32_t prefix_size = 64) {
  return commit_slot_ex(ccb_mem, buf_mem, /*prefix_mem=*/buf_mem,
                        /*split=*/false, buffer_index, buffer_slot_size,
                        slot_id, len, payload, checksum_size, metadata_size,
                        publisher_id, wake_subscribers, is_activation,
                        prefix_size);
}

template <class Mem, class WakeFn>
PublishResult commit_slot_split(Mem &ccb_mem, Mem &prefix_mem, int buffer_index,
                                int64_t buffer_slot_size, int slot_id,
                                size_t len, const void *payload,
                                int32_t checksum_size,                                 int32_t metadata_size,
                                WakeFn &&wake_subscribers,
                                int publisher_id = 0,
                                bool is_activation = false,
                                int32_t prefix_size = 64) {
  Mem unused{};
  return commit_slot_ex(ccb_mem, unused, prefix_mem, /*split=*/true,
                        buffer_index, buffer_slot_size, slot_id, len, payload,
                        checksum_size, metadata_size, publisher_id,
                        wake_subscribers, is_activation, prefix_size);
}

template <class Mem, class WaitFn, class WakeFn>
PublishResult publish(Mem &ccb_mem, Mem &buf_mem, int buffer_index,
                      int64_t buffer_slot_size, const void *data, size_t len,
                      bool reliable, int32_t checksum_size,
                      int32_t metadata_size, WaitFn &&wait_for_slot,
                      WakeFn &&wake_subscribers, int publisher_id = 0,
                      const ChannelCounters *counters = nullptr,
                      int32_t prefix_size = 64) {
  PublishResult out;
  if (data == nullptr && len != 0) {
    out.error = "bad ccb";
    return out;
  }
  ClaimResult claim =
      claim_slot(ccb_mem, buf_mem, buffer_index, buffer_slot_size, len,
                 reliable, wait_for_slot, publisher_id, counters, prefix_size);
  if (!claim.ok) {
    out.error = claim.error;
    return out;
  }
  if (len > 0 && claim.payload != nullptr) {
    std::memcpy(claim.payload, data, len);
  } else if (len > 0) {
    const size_t payload_off =
        SlotStride(buffer_slot_size, prefix_size) *
            static_cast<size_t>(claim.slot_id) +
        static_cast<size_t>(prefix_size);
    if (!buf_mem.write(payload_off, data, len)) {
      abandon_slot(ccb_mem, claim.slot_id, publisher_id);
      out.error = "payload write failed";
      return out;
    }
  }
  const void *checksum_src = claim.payload != nullptr ? claim.payload : data;
  return commit_slot(ccb_mem, buf_mem, buffer_index, buffer_slot_size,
                     claim.slot_id, len, checksum_src, checksum_size,
                     metadata_size, wake_subscribers, publisher_id,
                     /*is_activation=*/false, prefix_size);
}

template <class Mem>
ReleaseResult release_slot(Mem &ccb_mem, int slot_id, int subscriber_id,
                           bool reliable = false) {
  ReleaseResult r;
  ChannelView view = make_view(ccb_mem);
  if (view.Ccb() == nullptr) {
    r.error = "bad ccb";
    return r;
  }
  if (slot_id < 0 || slot_id >= view.NumSlots()) {
    r.error = "bad slot";
    return r;
  }
  MessageSlot *slot = view.Slot(slot_id);
  ReleasedMessage released =
      ReleaseMessageReference(view, slot, subscriber_id, reliable);
  r.ok = released.released || true;
  r.retired = released.retired;
  r.retired_slot_id = released.retirement_slot_id;
  return r;
}

/* Legacy overload: decrement without subscriber ownership bit. */
template <class Mem>
ReleaseResult release_slot(Mem &ccb_mem, int slot_id) {
  return release_slot(ccb_mem, slot_id, /*subscriber_id=*/0,
                      /*reliable=*/false);
}

/* Oldest committed message among the subscriber's available bits.
 * Slot id order is not publish order: a recycled low id can hold a newer
 * message while higher ids still hold older ones. */
inline int oldest_available_slot(const ChannelView &view, BitsetView available) {
  int best_id = -1;
  uint64_t best_ordinal = 0;
  uint64_t best_ts = 0;
  available.Traverse([&](int slot_id) {
    MessageSlot *slot = view.Slot(slot_id);
    const uint64_t ordinal = CommittedOrdinal(slot);
    if (ordinal == 0) {
      return;
    }
    const uint64_t ts = slot->timestamp.load(std::memory_order_relaxed);
    if (best_id < 0 || DeliveredBefore(ts, ordinal, best_ts, best_ordinal)) {
      best_id = slot_id;
      best_ordinal = ordinal;
      best_ts = ts;
    }
  });
  return best_id;
}

inline int newest_available_slot(const ChannelView &view, BitsetView available) {
  int best_id = -1;
  uint64_t best_ordinal = 0;
  uint64_t best_ts = 0;
  available.Traverse([&](int slot_id) {
    MessageSlot *slot = view.Slot(slot_id);
    const uint64_t ordinal = CommittedOrdinal(slot);
    if (ordinal == 0) {
      return;
    }
    if (slot->buffer_index.load(std::memory_order_relaxed) == -1) {
      return;
    }
    const uint64_t ts = slot->timestamp.load(std::memory_order_relaxed);
    if (best_id < 0 || DeliveredBefore(best_ts, best_ordinal, ts, ordinal)) {
      best_id = slot_id;
      best_ordinal = ordinal;
      best_ts = ts;
    }
  });
  return best_id;
}

struct VisibleSlot {
  int slot_id = -1;
  uint64_t ordinal = 0;
  uint64_t timestamp = 0;
  int vchan_id = -1;
};

inline void collect_visible_slots(const ChannelView &view, BitsetView available,
                                  std::vector<VisibleSlot> *out) {
  out->clear();
  available.Traverse([&](int slot_id) {
    MessageSlot *slot = view.Slot(slot_id);
    const uint64_t ordinal = CommittedOrdinal(slot);
    if (ordinal == 0) {
      return;
    }
    if (slot->buffer_index.load(std::memory_order_relaxed) == -1) {
      return;
    }
    VisibleSlot v;
    v.slot_id = slot_id;
    v.ordinal = ordinal;
    v.timestamp = slot->timestamp.load(std::memory_order_relaxed);
    v.vchan_id = slot->vchan_id.load(std::memory_order_relaxed);
    out->push_back(v);
  });
}

inline const VisibleSlot *newest_visible(const std::vector<VisibleSlot> &slots) {
  const VisibleSlot *best = nullptr;
  for (const VisibleSlot &s : slots) {
    if (best == nullptr ||
        DeliveredBefore(best->timestamp, best->ordinal, s.timestamp,
                        s.ordinal)) {
      best = &s;
    }
  }
  return best;
}

inline void apply_checksum(TakenMessage *r, const MessagePrefix &prefix,
                           const void *payload, size_t len,
                           const ReadOptions &opts) {
  r->checksum_error = false;
  if (!opts.verify_checksum || !prefix.HasChecksum()) {
    return;
  }
  if (payload == nullptr && len > 0) {
    r->checksum_error = true;
    r->error = "checksum requires contiguous payload";
  } else if (len > 0 && !message_checksum_ok(prefix, payload, len)) {
    r->checksum_error = true;
    r->error = "checksum mismatch";
  }
}

inline ReleaseResult ignore_activation(const ChannelView &view,
                                       MessageSlot *slot, int subscriber_id,
                                       bool reliable) {
  ReleaseResult r;
  if (slot == nullptr || !slot->sub_owners.ClearWasSet(subscriber_id)) {
    return r;
  }
  const uint64_t ordinal = slot->ordinal.load(std::memory_order_relaxed);
  const int vchan_id = slot->vchan_id.load(std::memory_order_relaxed);
  const int32_t retirement_slot_id =
      slot->bridged_slot_id.load(std::memory_order_relaxed);
  if (view.ReleaseSubscriberObligation(slot, subscriber_id, reliable,
                                       /*drop_ref=*/true, ordinal, vchan_id) &&
      view.TryRetireSlot(slot)) {
    r.retired = true;
    r.retired_slot_id = retirement_slot_id;
  }
  MarkMessageSeen(slot, reliable);
  r.ok = true;
  return r;
}

inline void skip_unread_except(const ChannelView &view, int subscriber_id,
                               bool reliable,
                               const std::vector<VisibleSlot> &snapshot,
                               int keep_slot_id) {
  for (const VisibleSlot &s : snapshot) {
    if (s.slot_id == keep_slot_id) {
      continue;
    }
    MessageSlot *slot = view.Slot(s.slot_id);
    (void)SkipUnreadMessage(view, slot, subscriber_id, reliable, s.ordinal,
                            s.vchan_id);
  }
}

/* PrefixSize can exceed sizeof(MessagePrefix) when checksum or metadata
 * extend past the 64-byte header. Checksum verification reads that tail, so
 * the prefix must stay mapped rather than copied into a 64-byte local. */
template <class Mem>
MessagePrefix *mapped_prefix(Mem &mem, size_t offset, int32_t prefix_size) {
  size_t n = prefix_size > static_cast<int32_t>(sizeof(MessagePrefix))
                 ? static_cast<size_t>(prefix_size)
                 : sizeof(MessagePrefix);
  return static_cast<MessagePrefix *>(mem.ptr(offset, n));
}

inline bool finish_taken(TakenMessage *r, const MessagePrefix &prefix,
                         const ReadOptions &opts) {
  r->is_activation = prefix.IsActivation();
  apply_checksum(r, prefix, r->payload, r->length, opts);
  if (r->checksum_error && !opts.pass_checksum_errors) {
    r->ok = false;
    return false;
  }
  if (r->is_activation && !opts.pass_activation) {
    r->ok = false;
    return false;
  }
  r->ok = true;
  return true;
}

template <class Mem, class PickFn, class WaitFn>
TakenMessage take_next(Mem &ccb_mem, PickFn &&pick_buffer, int sub_id,
                       WaitFn &&wait_for_message, ReadOptions opts = {}) {
  TakenMessage r;
  if (sub_id < 0 || sub_id >= kDaveOsMaxSlotOwners) {
    r.error = "bad args";
    return r;
  }
  ChannelView view = make_view(ccb_mem);
  if (view.Ccb() == nullptr) {
    r.error = "bad ccb";
    return r;
  }
  BitsetView available = view.AvailableSlots(sub_id);

  for (;;) {
    int slot_id = oldest_available_slot(view, available);
    if (slot_id >= 0 && available.ClearWasSet(slot_id)) {
      MessageSlot *slot = view.Slot(slot_id);
      const uint64_t ordinal = CommittedOrdinal(slot);
      if (ordinal == 0) {
        /* Seed can mark a publisher-owned generation. Keep the bit until
         * the commit makes the message claimable. */
        if (slot->ordinal.load(std::memory_order_relaxed) != 0) {
          available.Set(slot_id);
        }
        continue;
      }
      const uint64_t ts = slot->timestamp.load(std::memory_order_relaxed);
      const int older = oldest_available_slot(view, available);
      if (older >= 0) {
        MessageSlot *other = view.Slot(older);
        const uint64_t other_ordinal = CommittedOrdinal(other);
        const uint64_t other_ts =
            other->timestamp.load(std::memory_order_relaxed);
        if (other_ordinal != 0 &&
            DeliveredBefore(other_ts, other_ordinal, ts, ordinal)) {
          available.Set(slot_id);
          continue;
        }
      }
      const int vchan_id = slot->vchan_id.load(std::memory_order_relaxed);
      if (!ClaimMessageReference(view, slot, sub_id, opts.reliable, ordinal,
                                 vchan_id)) {
        available.Set(slot_id);
        continue;
      }
      MarkMessageSeen(slot, opts.reliable);
      const int buf_index =
          slot->buffer_index.load(std::memory_order_relaxed);
      int64_t buf_slot_size = 0;
      Mem buf_mem{};
      if (!pick_buffer(buf_index, &buf_slot_size, &buf_mem) ||
          buf_slot_size < 0) {
        UnclaimMessageReference(view, slot, sub_id, opts.reliable);
        available.Set(slot_id);
        r.error = "buffer not mapped";
        return r;
      }
      size_t len =
          static_cast<size_t>(slot->message_size.load(std::memory_order_acquire));
      const size_t stride = SlotStride(buf_slot_size, opts.prefix_size);
      const size_t prefix_off = stride * static_cast<size_t>(slot_id);
      const size_t payload_off =
          prefix_off + static_cast<size_t>(opts.prefix_size);
      MessagePrefix *prefix =
          mapped_prefix(buf_mem, prefix_off, opts.prefix_size);
      if (prefix == nullptr) {
        (void)ReleaseMessageReference(view, slot, sub_id, opts.reliable);
        r.error = "prefix read failed";
        return r;
      }
      void *payload = len == 0 ? nullptr : buf_mem.ptr(payload_off, len);
      r.slot_id = slot_id;
      r.buffer_index = buf_index;
      r.payload = payload;
      r.length = len;
      r.ordinal = ordinal;
      r.timestamp = ts;
      if (prefix->IsActivation() && !opts.pass_activation) {
        (void)ignore_activation(view, slot, sub_id, opts.reliable);
        r = TakenMessage{};
        continue;
      }
      if (!finish_taken(&r, *prefix, opts)) {
        return r;
      }
      return r;
    }
    if (!wait_for_message()) {
      r.error = "no message";
      return r;
    }
  }
}

template <class Mem, class PickPrefixFn, class PickPayloadFn, class WaitFn>
TakenMessage take_next_split(Mem &ccb_mem, PickPrefixFn &&pick_prefix,
                             PickPayloadFn &&pick_payload, int sub_id,
                             WaitFn &&wait_for_message, ReadOptions opts = {}) {
  TakenMessage r;
  if (sub_id < 0 || sub_id >= kDaveOsMaxSlotOwners) {
    r.error = "bad args";
    return r;
  }
  ChannelView view = make_view(ccb_mem);
  if (view.Ccb() == nullptr) {
    r.error = "bad ccb";
    return r;
  }
  BitsetView available = view.AvailableSlots(sub_id);
  for (;;) {
    int slot_id = oldest_available_slot(view, available);
    if (slot_id >= 0 && available.ClearWasSet(slot_id)) {
      MessageSlot *slot = view.Slot(slot_id);
      const uint64_t ordinal = CommittedOrdinal(slot);
      if (ordinal == 0) {
        if (slot->ordinal.load(std::memory_order_relaxed) != 0) {
          available.Set(slot_id);
        }
        continue;
      }
      const uint64_t ts = slot->timestamp.load(std::memory_order_relaxed);
      const int older = oldest_available_slot(view, available);
      if (older >= 0) {
        MessageSlot *other = view.Slot(older);
        const uint64_t other_ordinal = CommittedOrdinal(other);
        const uint64_t other_ts =
            other->timestamp.load(std::memory_order_relaxed);
        if (other_ordinal != 0 &&
            DeliveredBefore(other_ts, other_ordinal, ts, ordinal)) {
          available.Set(slot_id);
          continue;
        }
      }
      const int vchan_id = slot->vchan_id.load(std::memory_order_relaxed);
      if (!ClaimMessageReference(view, slot, sub_id, opts.reliable, ordinal,
                                 vchan_id)) {
        available.Set(slot_id);
        continue;
      }
      MarkMessageSeen(slot, opts.reliable);
      const int buf_index =
          slot->buffer_index.load(std::memory_order_relaxed);
      Mem prefix_mem{};
      if (!pick_prefix(buf_index, &prefix_mem)) {
        UnclaimMessageReference(view, slot, sub_id, opts.reliable);
        available.Set(slot_id);
        r.error = "prefix not mapped";
        return r;
      }
      size_t len =
          static_cast<size_t>(slot->message_size.load(std::memory_order_acquire));
      MessagePrefix *prefix = mapped_prefix(
          prefix_mem, SplitPrefixOffset(slot_id, opts.prefix_size),
          opts.prefix_size);
      if (prefix == nullptr) {
        (void)ReleaseMessageReference(view, slot, sub_id, opts.reliable);
        r.error = "prefix read failed";
        return r;
      }
      size_t capacity = 0;
      void *payload = nullptr;
      if (!pick_payload(buf_index, slot_id, &capacity, &payload)) {
        UnclaimMessageReference(view, slot, sub_id, opts.reliable);
        available.Set(slot_id);
        r.error = "payload not mapped";
        return r;
      }
      r.slot_id = slot_id;
      r.buffer_index = buf_index;
      r.payload = payload;
      r.length = len;
      r.ordinal = ordinal;
      r.timestamp = ts;
      if (prefix->IsActivation() && !opts.pass_activation) {
        (void)ignore_activation(view, slot, sub_id, opts.reliable);
        r = TakenMessage{};
        continue;
      }
      if (!finish_taken(&r, *prefix, opts)) {
        return r;
      }
      return r;
    }
    if (!wait_for_message()) {
      r.error = "no message";
      return r;
    }
  }
}

template <class Mem, class PickFn>
TakenMessage take_newest(Mem &ccb_mem, PickFn &&pick_buffer, int sub_id,
                         ReadOptions opts = {}) {
  TakenMessage r;
  if (sub_id < 0 || sub_id >= kDaveOsMaxSlotOwners) {
    r.error = "bad args";
    return r;
  }
  ChannelView view = make_view(ccb_mem);
  if (view.Ccb() == nullptr) {
    r.error = "bad ccb";
    return r;
  }
  BitsetView available = view.AvailableSlots(sub_id);
  const int attempts = view.NumSlots() * 4 + 4;
  std::vector<VisibleSlot> snapshot;
  snapshot.reserve(static_cast<size_t>(view.NumSlots()));
  for (int n = 0; n < attempts; n++) {
    collect_visible_slots(view, available, &snapshot);
    const VisibleSlot *newest = newest_visible(snapshot);
    if (newest == nullptr) {
      r.error = "no message";
      return r;
    }
    const int best_id = newest->slot_id;
    const uint64_t best_ordinal = newest->ordinal;
    const uint64_t best_ts = newest->timestamp;
    MessageSlot *slot = view.Slot(best_id);
    const uint64_t ordinal = CommittedOrdinal(slot);
    if (ordinal == 0 || ordinal != best_ordinal) {
      continue;
    }
    const int vchan_id = slot->vchan_id.load(std::memory_order_relaxed);
    if (!ClaimMessageReference(view, slot, sub_id, opts.reliable, ordinal,
                               vchan_id)) {
      continue;
    }
    available.Clear(best_id);
    MarkMessageSeen(slot, opts.reliable);
    const int buf_index = slot->buffer_index.load(std::memory_order_relaxed);
    int64_t buf_slot_size = 0;
    Mem buf_mem{};
    if (!pick_buffer(buf_index, &buf_slot_size, &buf_mem) ||
        buf_slot_size < 0) {
      UnclaimMessageReference(view, slot, sub_id, opts.reliable);
      r.error = "buffer not mapped";
      return r;
    }
    size_t len =
        static_cast<size_t>(slot->message_size.load(std::memory_order_acquire));
    const size_t stride = SlotStride(buf_slot_size, opts.prefix_size);
    const size_t prefix_off = stride * static_cast<size_t>(best_id);
    const size_t payload_off =
        prefix_off + static_cast<size_t>(opts.prefix_size);
    MessagePrefix *prefix =
        mapped_prefix(buf_mem, prefix_off, opts.prefix_size);
    if (prefix == nullptr) {
      (void)ReleaseMessageReference(view, slot, sub_id, opts.reliable);
      r.error = "prefix read failed";
      return r;
    }
    void *payload = len == 0 ? nullptr : buf_mem.ptr(payload_off, len);
    r.slot_id = best_id;
    r.buffer_index = buf_index;
    r.payload = payload;
    r.length = len;
    r.ordinal = ordinal;
    r.timestamp = best_ts;
    r.is_activation = prefix->IsActivation();
    if (r.is_activation && !opts.pass_activation) {
      apply_checksum(&r, *prefix, payload, len, opts);
      if (r.checksum_error && !opts.pass_checksum_errors) {
        return r;
      }
      (void)ignore_activation(view, slot, sub_id, opts.reliable);
      r = TakenMessage{};
      continue;
    }
    skip_unread_except(view, sub_id, opts.reliable, snapshot, best_id);
    if (!finish_taken(&r, *prefix, opts)) {
      return r;
    }
    return r;
  }
  r.error = "no message";
  return r;
}

template <class Mem, class PickPrefixFn, class PickPayloadFn>
TakenMessage take_newest_split(Mem &ccb_mem, PickPrefixFn &&pick_prefix,
                               PickPayloadFn &&pick_payload, int sub_id,
                               ReadOptions opts = {}) {
  TakenMessage r;
  if (sub_id < 0 || sub_id >= kDaveOsMaxSlotOwners) {
    r.error = "bad args";
    return r;
  }
  ChannelView view = make_view(ccb_mem);
  if (view.Ccb() == nullptr) {
    r.error = "bad ccb";
    return r;
  }
  BitsetView available = view.AvailableSlots(sub_id);
  const int attempts = view.NumSlots() * 4 + 4;
  std::vector<VisibleSlot> snapshot;
  snapshot.reserve(static_cast<size_t>(view.NumSlots()));
  for (int n = 0; n < attempts; n++) {
    collect_visible_slots(view, available, &snapshot);
    const VisibleSlot *newest = newest_visible(snapshot);
    if (newest == nullptr) {
      r.error = "no message";
      return r;
    }
    const int best_id = newest->slot_id;
    const uint64_t best_ordinal = newest->ordinal;
    const uint64_t best_ts = newest->timestamp;
    MessageSlot *slot = view.Slot(best_id);
    const uint64_t ordinal = CommittedOrdinal(slot);
    if (ordinal == 0 || ordinal != best_ordinal) {
      continue;
    }
    const int vchan_id = slot->vchan_id.load(std::memory_order_relaxed);
    if (!ClaimMessageReference(view, slot, sub_id, opts.reliable, ordinal,
                               vchan_id)) {
      continue;
    }
    available.Clear(best_id);
    MarkMessageSeen(slot, opts.reliable);
    const int buf_index = slot->buffer_index.load(std::memory_order_relaxed);
    Mem prefix_mem{};
    if (!pick_prefix(buf_index, &prefix_mem)) {
      UnclaimMessageReference(view, slot, sub_id, opts.reliable);
      r.error = "prefix not mapped";
      return r;
    }
    size_t len =
        static_cast<size_t>(slot->message_size.load(std::memory_order_acquire));
    MessagePrefix *prefix = mapped_prefix(
        prefix_mem, SplitPrefixOffset(best_id, opts.prefix_size),
        opts.prefix_size);
    if (prefix == nullptr) {
      (void)ReleaseMessageReference(view, slot, sub_id, opts.reliable);
      r.error = "prefix read failed";
      return r;
    }
    size_t capacity = 0;
    void *payload = nullptr;
    if (!pick_payload(buf_index, best_id, &capacity, &payload)) {
      UnclaimMessageReference(view, slot, sub_id, opts.reliable);
      r.error = "payload not mapped";
      return r;
    }
    r.slot_id = best_id;
    r.buffer_index = buf_index;
    r.payload = payload;
    r.length = len;
    r.ordinal = ordinal;
    r.timestamp = best_ts;
    r.is_activation = prefix->IsActivation();
    if (r.is_activation && !opts.pass_activation) {
      apply_checksum(&r, *prefix, payload, len, opts);
      if (r.checksum_error && !opts.pass_checksum_errors) {
        return r;
      }
      (void)ignore_activation(view, slot, sub_id, opts.reliable);
      r = TakenMessage{};
      continue;
    }
    skip_unread_except(view, sub_id, opts.reliable, snapshot, best_id);
    if (!finish_taken(&r, *prefix, opts)) {
      return r;
    }
    return r;
  }
  r.error = "no message";
  return r;
}

template <class Mem, class PickFn, class WaitFn>
ReadResult read_next(Mem &ccb_mem, PickFn &&pick_buffer, int sub_id, void *out,
                     size_t cap, WaitFn &&wait_for_message,
                     ReadOptions opts = {}) {
  ReadResult r;
  if (out == nullptr) {
    r.error = "bad args";
    return r;
  }
  TakenMessage t =
      take_next(ccb_mem, pick_buffer, sub_id, wait_for_message, opts);
  if (t.slot_id < 0 && !t.ok) {
    r.error = t.error;
    r.checksum_error = t.checksum_error;
    return r;
  }
  size_t copy = t.length > cap ? cap : t.length;
  if (t.ok || t.checksum_error) {
    if (t.payload != nullptr) {
      std::memcpy(out, t.payload, copy);
    } else if (copy > 0) {
      int64_t buf_slot_size = 0;
      Mem buf_mem{};
      if (!pick_buffer(t.buffer_index, &buf_slot_size, &buf_mem)) {
        ReleaseResult rel =
            release_slot(ccb_mem, t.slot_id, sub_id, opts.reliable);
        r.retired = rel.retired;
        r.retired_slot_id = rel.retired_slot_id;
        r.error = "buffer not mapped";
        return r;
      }
      const size_t stride = SlotStride(buf_slot_size, opts.prefix_size);
      const size_t payload_off =
          stride * static_cast<size_t>(t.slot_id) +
          static_cast<size_t>(opts.prefix_size);
      if (!buf_mem.read(payload_off, out, copy)) {
        ReleaseResult rel =
            release_slot(ccb_mem, t.slot_id, sub_id, opts.reliable);
        r.retired = rel.retired;
        r.retired_slot_id = rel.retired_slot_id;
        r.error = "payload read failed";
        return r;
      }
    }
  }
  ReleaseResult rel = release_slot(ccb_mem, t.slot_id, sub_id, opts.reliable);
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

/* Reliable publishers always send a 1-byte activation message at create.
 * Unreliable publishers send one only when SetActivate is requested.
 * Activation may claim a slot before any subscriber has joined. */
template <class Mem, class WaitFn, class WakeFn>
PublishResult activate_publisher(Mem &ccb_mem, Mem &buf_mem, int buffer_index,
                                 int64_t buffer_slot_size, bool reliable,
                                 int32_t checksum_size, int32_t metadata_size,
                                 WaitFn &&wait_for_slot,
                                 WakeFn &&wake_subscribers, int publisher_id,
                                 const ChannelCounters *counters,
                                 int32_t prefix_size = 64) {
  PublishResult out;
  ChannelView view = make_view(ccb_mem);
  ChannelControlBlock *ccb = view.Ccb();
  if (ccb == nullptr) {
    out.error = "bad ccb";
    return out;
  }
  if (ccb->activation_tracker.IsActivated(-1)) {
    out.ok = true;
    return out;
  }
  ClaimResult claim = claim_slot(
      ccb_mem, buf_mem, buffer_index, buffer_slot_size, /*want_capacity=*/1,
      reliable, wait_for_slot, publisher_id, counters, prefix_size,
      /*allow_no_subscribers=*/true);
  if (!claim.ok) {
    out.error = claim.error;
    return out;
  }
  uint8_t dummy = 0;
  if (claim.payload != nullptr) {
    *static_cast<uint8_t *>(claim.payload) = dummy;
  } else {
    const size_t payload_off =
        SlotStride(buffer_slot_size, prefix_size) *
            static_cast<size_t>(claim.slot_id) +
        static_cast<size_t>(prefix_size);
    if (!buf_mem.write(payload_off, &dummy, 1)) {
      abandon_slot(ccb_mem, claim.slot_id, publisher_id);
      out.error = "payload write failed";
      return out;
    }
  }
  const void *src = claim.payload != nullptr ? claim.payload : &dummy;
  return commit_slot(ccb_mem, buf_mem, buffer_index, buffer_slot_size,
                     claim.slot_id, /*len=*/1, src, checksum_size,
                     metadata_size, wake_subscribers, publisher_id,
                     /*is_activation=*/true, prefix_size);
}

template <class Mem, class WaitFn, class WakeFn>
PublishResult activate_publisher_split(
    Mem &ccb_mem, Mem &prefix_mem, Mem &payload_mem, int buffer_index,
    int64_t buffer_slot_size, bool reliable, int32_t checksum_size,
    int32_t metadata_size, WaitFn &&wait_for_slot, WakeFn &&wake_subscribers,
    int publisher_id, const ChannelCounters *counters,
    int32_t prefix_size = 64) {
  PublishResult out;
  ChannelView view = make_view(ccb_mem);
  ChannelControlBlock *ccb = view.Ccb();
  if (ccb == nullptr) {
    out.error = "bad ccb";
    return out;
  }
  if (ccb->activation_tracker.IsActivated(-1)) {
    out.ok = true;
    return out;
  }
  ClaimResult claim = claim_slot_split(
      ccb_mem, prefix_mem, payload_mem, buffer_index, buffer_slot_size,
      /*want_capacity=*/1, reliable, wait_for_slot, nullptr, 0, publisher_id,
      counters, prefix_size, /*allow_no_subscribers=*/true);
  if (!claim.ok) {
    out.error = claim.error;
    return out;
  }
  uint8_t dummy = 0;
  if (claim.payload == nullptr) {
    abandon_slot(ccb_mem, claim.slot_id, publisher_id);
    out.error = "payload map failed";
    return out;
  }
  *static_cast<uint8_t *>(claim.payload) = dummy;
  return commit_slot_split(ccb_mem, prefix_mem, buffer_index, buffer_slot_size,
                           claim.slot_id, /*len=*/1, claim.payload,
                           checksum_size, metadata_size, wake_subscribers,
                           publisher_id, /*is_activation=*/true, prefix_size);
}

} // namespace ops
} // namespace subspace
