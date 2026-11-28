#include "subspace/pubsub.h"

#include "device.h"
#include "eventfd.h"
#include "file.h"
#include "subspace/channel.h"
#include "subspace/shm_file.h"
#include "subspace/shm_layout.h"
#include "thread.h"

#include <atomic>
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

/* Fixed CCB header — always in page 0 (120 bytes). */
ChannelControlBlock* ccb_header(Vnode* vn) {
  return static_cast<ChannelControlBlock*>(
      shm_kptr(vn, 0, sizeof(ChannelControlBlock)));
}

std::atomic<uint64_t>* ccb_word(Vnode* vn, size_t offset) {
  return static_cast<std::atomic<uint64_t>*>(
      shm_kptr(vn, offset, sizeof(uint64_t)));
}

/* MessageSlot fields accessed individually so a slot may straddle pages. */
size_t slot_field_off(int slot_id, size_t field) {
  return SlotsOffset() + sizeof(MessageSlot) * static_cast<size_t>(slot_id) +
         field;
}

std::atomic<uint64_t>* slot_refs(Vnode* vn, int slot_id) {
  return ccb_word(vn, slot_field_off(slot_id, offsetof(MessageSlot, refs)));
}

std::atomic<uint64_t>* slot_ordinal(Vnode* vn, int slot_id) {
  return ccb_word(vn, slot_field_off(slot_id, offsetof(MessageSlot, ordinal)));
}

std::atomic<uint64_t>* slot_message_size(Vnode* vn, int slot_id) {
  return ccb_word(vn,
                  slot_field_off(slot_id, offsetof(MessageSlot, message_size)));
}

bool bitset_clear_was_set(Vnode* vn, size_t bits_off, size_t bit) {
  auto* atom = ccb_word(vn, bits_off + (bit / 64) * sizeof(uint64_t));
  if (atom == nullptr) {
    return false;
  }
  uint64_t mask = uint64_t{1} << (bit % 64);
  uint64_t old = atom->fetch_and(~mask, std::memory_order_acquire);
  return (old & mask) != 0;
}

void bitset_set(Vnode* vn, size_t bits_off, size_t bit) {
  auto* atom = ccb_word(vn, bits_off + (bit / 64) * sizeof(uint64_t));
  if (atom == nullptr) {
    return;
  }
  atom->fetch_or(uint64_t{1} << (bit % 64), std::memory_order_release);
}

int bitset_find_first(Vnode* vn, size_t bits_off, size_t nbits) {
  size_t nw = BitsToWords(nbits);
  for (size_t i = 0; i < nw; i++) {
    auto* atom = ccb_word(vn, bits_off + i * sizeof(uint64_t));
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
  if (!valid() || data == nullptr || !channel_->ccb.vnode) {
    return kerr_t<uint64_t>(KError::Inval);
  }
  Vnode* ccb_vn = channel_->ccb.vnode.get();
  ChannelControlBlock* hdr = ccb_header(ccb_vn);
  if (hdr == nullptr) {
    return kerr_t<uint64_t>(KError::Inval);
  }
  if (len > static_cast<size_t>(hdr->slot_size)) {
    return kerr_t<uint64_t>(KError::Inval);
  }
  if (!channel_->buffer.vnode) {
    return kerr_t<uint64_t>(KError::Inval);
  }

  const int num_slots = hdr->num_slots;
  const size_t free_off = FreeBitsOffset(num_slots);
  int slot_id = -1;
  for (;;) {
    for (int attempt = 0; attempt < num_slots; attempt++) {
      int cand =
          bitset_find_first(ccb_vn, free_off, static_cast<size_t>(num_slots));
      if (cand < 0) {
        break;
      }
      if (bitset_clear_was_set(ccb_vn, free_off, static_cast<size_t>(cand))) {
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

  auto* refs = slot_refs(ccb_vn, slot_id);
  auto* ordinal_a = slot_ordinal(ccb_vn, slot_id);
  auto* msize_a = slot_message_size(ccb_vn, slot_id);
  if (refs == nullptr || ordinal_a == nullptr || msize_a == nullptr) {
    bitset_set(ccb_vn, free_off, static_cast<size_t>(slot_id));
    return kerr_t<uint64_t>(KError::Fault);
  }

  if (auto st =
          write_slot_payload(channel_, slot_id, data, len, hdr->slot_size);
      !st) {
    bitset_set(ccb_vn, free_off, static_cast<size_t>(slot_id));
    return kerr_t<uint64_t>(st.error());
  }

  uint64_t ordinal =
      hdr->next_ordinal.fetch_add(1, std::memory_order_relaxed);
  ordinal_a->store(ordinal, std::memory_order_relaxed);
  msize_a->store(len, std::memory_order_relaxed);

  uint64_t active =
      hdr->active_subscribers.load(std::memory_order_acquire);
  int pending = 0;
  for (int s = 0; s < kDaveOsMaxSlotOwners; s++) {
    if ((active >> s) & 1) {
      pending++;
      bitset_set(ccb_vn, AvailableBitsOffset(num_slots, s),
                 static_cast<size_t>(slot_id));
    }
  }

  MessagePrefix prefix{};
  prefix.slot_id = slot_id;
  prefix.message_size = len;
  prefix.ordinal = ordinal;
  prefix.vchan_id = -1;
  if (auto st = write_prefix(channel_, slot_id, prefix, hdr->slot_size); !st) {
    bitset_set(ccb_vn, free_off, static_cast<size_t>(slot_id));
    return kerr_t<uint64_t>(st.error());
  }

  hdr->total_messages.fetch_add(1, std::memory_order_relaxed);
  hdr->total_bytes.fetch_add(len, std::memory_order_relaxed);
  channel_->total_messages++;
  channel_->total_bytes += len;
  if (static_cast<int64_t>(len) > channel_->max_message_size) {
    channel_->max_message_size = static_cast<int64_t>(len);
  }

  if (pending == 0) {
    refs->store(0, std::memory_order_release);
    bitset_set(ccb_vn, free_off, static_cast<size_t>(slot_id));
  } else {
    refs->store(static_cast<uint64_t>(pending), std::memory_order_release);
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
  if (subscriber_id_ >= kDaveOsMaxSlotOwners) {
    return kerr_t<size_t>(KError::Inval);
  }

  Vnode* ccb_vn = nullptr;
  ChannelControlBlock* hdr = nullptr;
  for (;;) {
    if (channel_->ccb.vnode) {
      ccb_vn = channel_->ccb.vnode.get();
      hdr = ccb_header(ccb_vn);
      if (hdr != nullptr) {
        break;
      }
      return kerr_t<size_t>(KError::Inval);
    }
    if (!wait) {
      return kerr_t<size_t>(KError::Again);
    }
    thread_yield();
  }
  if (!channel_->buffer.vnode) {
    return kerr_t<size_t>(KError::Inval);
  }

  const int num_slots = hdr->num_slots;
  const size_t avail_off = AvailableBitsOffset(num_slots, subscriber_id_);
  const size_t free_off = FreeBitsOffset(num_slots);

  for (;;) {
    int slot_id =
        bitset_find_first(ccb_vn, avail_off, static_cast<size_t>(num_slots));
    if (slot_id >= 0 &&
        bitset_clear_was_set(ccb_vn, avail_off, static_cast<size_t>(slot_id))) {
      auto* refs = slot_refs(ccb_vn, slot_id);
      auto* msize_a = slot_message_size(ccb_vn, slot_id);
      if (refs == nullptr || msize_a == nullptr) {
        return kerr_t<size_t>(KError::Fault);
      }
      size_t len =
          static_cast<size_t>(msize_a->load(std::memory_order_acquire));
      size_t copy = len;
      if (copy > cap) {
        copy = cap;
      }
      if (auto st =
              read_slot_payload(channel_, slot_id, out, copy, hdr->slot_size);
          !st) {
        return kerr_t<size_t>(st.error());
      }

      uint64_t left = refs->fetch_sub(1, std::memory_order_acq_rel) - 1;
      if (left == 0) {
        bitset_set(ccb_vn, free_off, static_cast<size_t>(slot_id));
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
