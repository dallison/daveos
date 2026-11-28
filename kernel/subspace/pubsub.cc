#include "subspace/pubsub.h"

#include "device.h"
#include "eventfd.h"
#include "file.h"
#include "subspace/channel.h"
#include "subspace/shm_file.h"
#include "thread.h"

#include <cstring>

namespace subspace {

namespace {

EventFd* file_efd(const KRefPtr<File>& f) {
  if (!f) {
    return nullptr;
  }
  Device* d = f->device();
  return d != nullptr ? d->as_eventfd() : nullptr;
}

void wake_efd(const KRefPtr<File>& f) {
  if (EventFd* e = file_efd(f); e != nullptr) {
    (void)e->try_add(1);
  }
}

KStatus write_slot_payload(Channel* ch, int slot_id, const void* data,
                           size_t len, int32_t slot_size) {
  const size_t stride = SlotStride(slot_size);
  const size_t off =
      stride * static_cast<size_t>(slot_id) + kMessagePrefixSize;
  return shm_kwrite(ch->buffer.vnode.get(), off, data, len);
}

KStatus read_slot_payload(Channel* ch, int slot_id, void* out, size_t copy,
                          int32_t slot_size) {
  const size_t stride = SlotStride(slot_size);
  const size_t off =
      stride * static_cast<size_t>(slot_id) + kMessagePrefixSize;
  return shm_kread(ch->buffer.vnode.get(), off, out, copy);
}

KStatus write_prefix(Channel* ch, int slot_id, const MessagePrefix& prefix,
                     int32_t slot_size) {
  const size_t stride = SlotStride(slot_size);
  const size_t off = stride * static_cast<size_t>(slot_id);
  return shm_kwrite(ch->buffer.vnode.get(), off, &prefix, sizeof(prefix));
}

}  // namespace

KResult<uint64_t> Publisher::publish(const void* data, size_t len) {
  if (!valid() || data == nullptr) {
    return kerr_t<uint64_t>(KError::Inval);
  }
  if (len > static_cast<size_t>(ccb_->slot_size)) {
    return kerr_t<uint64_t>(KError::Inval);
  }
  if (!channel_->buffer.vnode) {
    return kerr_t<uint64_t>(KError::Inval);
  }

  const int num_slots = ccb_->num_slots;
  uint64_t* free_bits = CcbFreeWords(ccb_);
  int slot_id = -1;
  for (;;) {
    for (int attempt = 0; attempt < num_slots; attempt++) {
      int cand = BitSetFindFirst(free_bits, static_cast<size_t>(num_slots));
      if (cand < 0) {
        break;
      }
      if (BitSetClearWasSet(free_bits, static_cast<size_t>(cand))) {
        slot_id = cand;
        break;
      }
    }
    if (slot_id >= 0) {
      break;
    }
    if (!reliable_) {
      return kerr_t<uint64_t>(KError::Again);
    }
    thread_yield();
  }

  MessageSlot* slots = CcbSlots(ccb_);
  MessageSlot* slot = &slots[slot_id];
  if (auto st = write_slot_payload(channel_, slot_id, data, len, ccb_->slot_size);
      !st) {
    BitSetSet(free_bits, static_cast<size_t>(slot_id));
    return kerr_t<uint64_t>(st.error());
  }

  uint64_t ordinal =
      ccb_->next_ordinal.fetch_add(1, std::memory_order_relaxed);
  slot->ordinal.store(ordinal, std::memory_order_relaxed);
  slot->message_size.store(len, std::memory_order_relaxed);

  uint64_t active =
      ccb_->active_subscribers.load(std::memory_order_acquire);
  int pending = 0;
  for (int s = 0; s < kDaveOsMaxSlotOwners; s++) {
    if ((active >> s) & 1) {
      pending++;
      BitSetSet(CcbAvailableWords(ccb_, s), static_cast<size_t>(slot_id));
    }
  }

  MessagePrefix prefix{};
  prefix.slot_id = slot_id;
  prefix.message_size = len;
  prefix.ordinal = ordinal;
  prefix.vchan_id = -1;
  if (auto st = write_prefix(channel_, slot_id, prefix, ccb_->slot_size); !st) {
    BitSetSet(free_bits, static_cast<size_t>(slot_id));
    return kerr_t<uint64_t>(st.error());
  }

  ccb_->total_messages.fetch_add(1, std::memory_order_relaxed);
  ccb_->total_bytes.fetch_add(len, std::memory_order_relaxed);
  channel_->total_messages++;
  channel_->total_bytes += len;
  if (static_cast<int64_t>(len) > channel_->max_message_size) {
    channel_->max_message_size = static_cast<int64_t>(len);
  }

  if (pending == 0) {
    slot->refs.store(0, std::memory_order_release);
    BitSetSet(free_bits, static_cast<size_t>(slot_id));
  } else {
    slot->refs.store(static_cast<uint64_t>(pending), std::memory_order_release);
    for (auto& sub : channel_->subs) {
      wake_efd(sub.trigger);
    }
  }
  return ordinal;
}

KResult<size_t> Subscriber::read(void* out, size_t cap, bool wait) {
  if (channel_ == nullptr || out == nullptr || subscriber_id_ < 0) {
    return kerr_t<size_t>(KError::Inval);
  }
  /* Subscriber-first: CCB appears when the first publisher allocates. */
  while (ccb_ == nullptr) {
    if (channel_->ccb.vnode) {
      ccb_ = static_cast<ChannelControlBlock*>(
          shm_kbase(channel_->ccb.vnode.get(), channel_->ccb.size));
      if (ccb_ == nullptr) {
        return kerr_t<size_t>(KError::Inval);
      }
      break;
    }
    if (!wait) {
      return kerr_t<size_t>(KError::Again);
    }
    thread_yield();
  }
  if (subscriber_id_ >= kDaveOsMaxSlotOwners) {
    return kerr_t<size_t>(KError::Inval);
  }
  if (!channel_->buffer.vnode) {
    return kerr_t<size_t>(KError::Inval);
  }

  uint64_t* avail = CcbAvailableWords(ccb_, subscriber_id_);
  const int num_slots = ccb_->num_slots;

  for (;;) {
    int slot_id = BitSetFindFirst(avail, static_cast<size_t>(num_slots));
    if (slot_id >= 0 &&
        BitSetClearWasSet(avail, static_cast<size_t>(slot_id))) {
      MessageSlot* slots = CcbSlots(ccb_);
      MessageSlot* slot = &slots[slot_id];
      size_t len = static_cast<size_t>(
          slot->message_size.load(std::memory_order_acquire));
      size_t copy = len;
      if (copy > cap) {
        copy = cap;
      }
      if (auto st =
              read_slot_payload(channel_, slot_id, out, copy, ccb_->slot_size);
          !st) {
        return kerr_t<size_t>(st.error());
      }

      uint64_t left =
          slot->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
      if (left == 0) {
        BitSetSet(CcbFreeWords(ccb_), static_cast<size_t>(slot_id));
        for (auto& pub : channel_->pubs) {
          if (pub.reliable) {
            wake_efd(pub.trigger);
          }
        }
      }
      return len;
    }
    if (!wait) {
      return kerr_t<size_t>(KError::Again);
    }
    thread_yield();
  }
}

}  // namespace subspace
