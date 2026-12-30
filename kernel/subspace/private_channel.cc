#include "subspace/private_channel.h"

#include "board.h"
#include "memfd.h"
#include "timer.h"
#include "uaccess.h"

#include <atomic>
#include <cstring>

namespace subspace {

KStatus PrivateChannel::create(const char* name, int64_t slot_size) {
  const size_t ccb_bytes = CcbSizeBytes(kSlots);
  const size_t buf_bytes = BufferSizeBytes(slot_size, kSlots);
  auto ccb = shm_create(name, ccb_bytes, /*contiguous=*/true,
                        /*anonymous=*/true);
  if (!ccb) {
    return kerr(ccb.error());
  }
  auto buf = shm_create(name, buf_bytes, /*contiguous=*/true,
                        /*anonymous=*/true);
  if (!buf) {
    return kerr(buf.error());
  }
  auto* base = static_cast<ChannelControlBlock*>(
      shm_kptr(ccb->vnode.get(), 0, ccb_bytes));
  auto* slots = static_cast<uint8_t*>(shm_kptr(buf->vnode.get(), 0, buf_bytes));
  auto efd = EventFd::create(0, 0);
  if (base == nullptr || slots == nullptr || !efd) {
    return kerr(KError::Nomem);
  }
  auto trigger = File::open_eventfd(std::move(efd));
  if (!trigger) {
    return kerr(KError::Nomem);
  }

  /* The peer gets writable fds; it must not be able to change their size. */
  constexpr uint32_t kFixedSize = kFSealSeal | kFSealShrink | kFSealGrow;
  ccb->vnode->init_memfd(kFixedSize);
  buf->vnode->init_memfd(kFixedSize);

  /* Nobody else can see the block yet, so the ordinary helpers are safe. */
  InitCcb(base, ccb_bytes, name, kSlots, static_cast<int32_t>(slot_size));
  base->num_buffers.store(1, std::memory_order_relaxed);
  base->sub_vchan_ids[kUserId] = -1;
  base->num_subs.AddSubscriber(-1);
  base->subscribers.SetSeqCst(kUserId);
  /* Otherwise a reliable publisher starts with a dummy message. */
  base->activation_tracker.Activate(-1);

  ccb_ = std::move(*ccb);
  buf_ = std::move(*buf);
  ccb_base_ = base;
  buf_base_ = slots;
  slot_size_ = slot_size;
  trigger_ = std::move(trigger);
  return kok();
}

void PrivateChannel::wake() {
  if (!trigger_) {
    return;
  }
  if (Device* d = trigger_->device(); d != nullptr) {
    if (EventFd* e = d->as_eventfd(); e != nullptr) {
      (void)e->try_add(1);
    }
  }
}

KStatus PrivateChannel::publish(const void* head, size_t head_len,
                                uintptr_t user_tail, size_t tail_len,
                                bool tail_is_kernel) {
  const size_t max = static_cast<size_t>(slot_size_);
  if (ccb_base_ == nullptr || head_len > max || tail_len > max - head_len) {
    return kerr(KError::Inval);
  }
  const size_t len = head_len + tail_len;
  /* Released means that the subscriber has nothing pending and holds no
   * reference, which is also the state of a slot that was never used. */
  int id = -1;
  for (int n = 0; n < kSlots; n++) {
    const int candidate = (next_slot_ + n) % kSlots;
    const uint64_t refs = ccb_base_->slots[candidate].refs.load(
        std::memory_order_acquire);
    if ((refs & (kPubOwned | kRefsMask)) == 0 && PendingCount(refs) == 0) {
      id = candidate;
      break;
    }
  }
  if (id < 0) {
    return kerr(KError::Again);
  }
  /* The slot is still free if this fails. It can sleep; the caller's lock
   * keeps other publishers out. */
  if (tail_len != 0) {
    if (tail_is_kernel) {
      std::memcpy(payload(id) + head_len,
                  reinterpret_cast<const void*>(user_tail), tail_len);
    } else if (auto st = UAccess::copyin(payload(id) + head_len, user_tail,
                                         tail_len);
               !st) {
      return st;
    }
  }
  next_slot_ = (id + 1) % kSlots;

  MessageSlot& slot = ccb_base_->slots[id];
  const uint64_t ordinal = next_ordinal_++;
  const uint64_t now = timer.monotonic_ns();
  slot.refs.store(kPubOwned | static_cast<uint64_t>(kUserId),
                  std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_release);

  std::memcpy(payload(id), head, head_len);
  MessagePrefix header{};
  header.message_size = len;
  header.ordinal = ordinal;
  header.timestamp = now;
  header.vchan_id = -1;
  header.slot_id = id;
  std::memcpy(prefix(id), &header, sizeof(header));

  slot.ordinal.store(ordinal, std::memory_order_relaxed);
  slot.timestamp.store(now, std::memory_order_relaxed);
  slot.message_size.store(len, std::memory_order_relaxed);
  slot.buffer_index.store(0, std::memory_order_relaxed);
  slot.vchan_id.store(-1, std::memory_order_relaxed);
  slot.bridged_slot_id.store(id, std::memory_order_relaxed);
  slot.flags.store(0, std::memory_order_relaxed);
  slot.pending_subs.Set(kUserId);
  const ChannelView v = view();
  v.RetiredSlots().Clear(id);
  /* A subscriber that sees the bit must see the ordinal: it drops the bit of
   * a slot whose ordinal is 0. */
  std::atomic_thread_fence(std::memory_order_release);
  v.AvailableSlots(kUserId).Set(id);
  /* Commit: the subscriber ignores the slot until it is not kPubOwned. */
  slot.refs.store(BuildRefsBitField(ordinal, -1, /*pending=*/1),
                  std::memory_order_release);
  wake();
  return kok();
}

PrivateChannel::Taken PrivateChannel::take(Message* out) {
  if (ccb_base_ == nullptr) {
    return Taken::Empty;
  }
  const ChannelView v = view();
  int id = -1;
  uint64_t refs = 0;
  uint64_t ordinal = 0;
  uint64_t timestamp = 0;
  for (int i = 0; i < kSlots; i++) {
    if (!v.AvailableSlots(kUserId).IsSet(i)) {
      continue;
    }
    MessageSlot& s = ccb_base_->slots[i];
    const uint64_t r = s.refs.load(std::memory_order_acquire);
    const uint64_t o = s.ordinal.load(std::memory_order_relaxed);
    if ((r & kPubOwned) != 0 || o == 0 ||
        (o & kOrdinalMask) != ((r >> kOrdinalShift) & kOrdinalMask)) {
      continue; /* still being published */
    }
    const uint64_t t = s.timestamp.load(std::memory_order_relaxed);
    if (id < 0 || t < timestamp || (t == timestamp && o < ordinal)) {
      id = i;
      refs = r;
      ordinal = o;
      timestamp = t;
    }
  }
  if (id < 0) {
    return Taken::Empty;
  }

  MessageSlot& slot = ccb_base_->slots[id];
  const uint64_t size = slot.message_size.load(std::memory_order_relaxed);
  *out = Message{payload(id), static_cast<size_t>(size), id, refs, ordinal};
  if (size > static_cast<uint64_t>(slot_size_) ||
      slot.buffer_index.load(std::memory_order_relaxed) != 0) {
    release(*out);
    return Taken::Corrupt;
  }
  return Taken::Message;
}

KResult<uintptr_t> PrivateChannel::publisher_pa(int slot, size_t off) const {
  if (ccb_base_ == nullptr || slot < 0 || slot >= kSlots ||
      off >= static_cast<size_t>(slot_size_)) {
    return kerr_t<uintptr_t>(KError::Inval);
  }
  /* A claimed lease is exactly kPubOwned|owner (TryClaimSlot). Publishing
   * or cancelling clears it, so this cannot alias a live message. */
  const uint64_t refs =
      ccb_base_->slots[slot].refs.load(std::memory_order_acquire);
  if ((refs & (kPubOwned | kRefsMask)) !=
      (kPubOwned | static_cast<uint64_t>(kUserId))) {
    return kerr_t<uintptr_t>(KError::Inval);
  }
  return virt_to_phys(reinterpret_cast<uintptr_t>(payload(slot) + off));
}

KResult<uintptr_t> PrivateChannel::subscriber_pa(int slot, size_t off) const {
  if (ccb_base_ == nullptr || slot < 0 || slot >= kSlots ||
      off >= static_cast<size_t>(slot_size_)) {
    return kerr_t<uintptr_t>(KError::Inval);
  }
  /* Published, ordinal committed, unretired, and either still available
   * or actively held by the subscriber (subspace_read_message clears
   * AvailableSlots and bumps refs&kRefsMask while the message is held). */
  const ChannelView v = view();
  MessageSlot& s = ccb_base_->slots[slot];
  const uint64_t refs = s.refs.load(std::memory_order_acquire);
  const uint64_t ordinal = s.ordinal.load(std::memory_order_relaxed);
  const bool held_or_avail =
      (refs & kRefsMask) != 0 || v.AvailableSlots(kUserId).IsSet(slot);
  if ((refs & kPubOwned) != 0 || ordinal == 0 ||
      (ordinal & kOrdinalMask) != ((refs >> kOrdinalShift) & kOrdinalMask) ||
      !held_or_avail || v.RetiredSlots().IsSet(slot)) {
    return kerr_t<uintptr_t>(KError::Inval);
  }
  return virt_to_phys(reinterpret_cast<uintptr_t>(payload(slot) + off));
}

void PrivateChannel::release(const Message& msg) {
  const ChannelView v = view();
  MessageSlot& slot = ccb_base_->slots[msg.slot];
  /* The publisher may claim the slot as soon as it is marked seen, so
   * everything that belongs to this message is finished first. */
  slot.pending_subs.Clear(kUserId);
  v.AvailableSlots(kUserId).Clear(msg.slot);
  slot.flags.fetch_or(kMessageSeen | kMessageSeenByReliable,
                      std::memory_order_release);
  uint64_t expected = msg.refs;
  if (slot.refs.compare_exchange_strong(
          expected, BuildRefsBitField(msg.ordinal, -1, /*pending=*/0),
          std::memory_order_acq_rel, std::memory_order_relaxed)) {
    v.RetiredSlots().Set(msg.slot);
  }
}

}  // namespace subspace
