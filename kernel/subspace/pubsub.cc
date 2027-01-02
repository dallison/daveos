#include "subspace/pubsub.h"

#include "device.h"
#include "eventfd.h"
#include "file.h"
#include "subspace/channel.h"
#include "subspace/channel_ops.h"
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

EventFd* user_poll_efd(Channel* ch, int id, bool is_publisher) {
  if (ch == nullptr) {
    return nullptr;
  }
  if (is_publisher) {
    for (auto& u : ch->pubs) {
      if (u.id == id) {
        return file_efd(u.poll);
      }
    }
  } else {
    for (auto& u : ch->subs) {
      if (u.id == id) {
        return file_efd(u.poll);
      }
    }
  }
  return nullptr;
}

KStatus wait_peer(EventFd* efd) {
  if (efd == nullptr) {
    thread_yield();
    return kok();
  }
  if (auto st = efd->wait_read(); !st) {
    if (st.error() == KError::Again) {
      thread_yield();
      return kok();
    }
    return kerr(st.error());
  }
  return kok();
}

struct ShmMem {
  Vnode* vn = nullptr;

  void* ptr(size_t offset, size_t len) const {
    return shm_kptr(vn, offset, len);
  }
  bool write(size_t offset, const void* src, size_t len) const {
    return shm_kwrite(vn, offset, src, len).has_value();
  }
  bool read(size_t offset, void* dst, size_t len) const {
    return shm_kread(vn, offset, dst, len).has_value();
  }
};

}  // namespace

void Publisher::cancel_publish() {
  if (pending_slot_id_ < 0 || channel_ == nullptr || !channel_->ccb.vnode) {
    pending_slot_id_ = -1;
    pending_buffer_index_ = -1;
    pending_payload_ = nullptr;
    pending_capacity_ = 0;
    return;
  }
  ShmMem ccb_mem{channel_->ccb.vnode.get()};
  ops::abandon_slot(ccb_mem, pending_slot_id_, publisher_id_);
  pending_slot_id_ = -1;
  pending_buffer_index_ = -1;
  pending_payload_ = nullptr;
  pending_capacity_ = 0;
}

KRefPtr<File> Publisher::poll_file() const {
  if (channel_ == nullptr || publisher_id_ < 0) {
    return {};
  }
  for (auto& u : channel_->pubs) {
    if (u.id == publisher_id_) {
      return u.poll;
    }
  }
  return {};
}

bool Publisher::slot_ready() const {
  return has_pending() || unclaimed_slot_ready();
}

bool Publisher::unclaimed_slot_ready() const {
  if (channel_ == nullptr || !channel_->ccb.vnode || channel_->num_slots < 1) {
    return false;
  }
  const size_t bytes = CcbSizeBytes(channel_->num_slots);
  void* base = shm_kptr(channel_->ccb.vnode.get(), 0, bytes);
  if (base == nullptr) {
    return false;
  }
  ChannelView view(static_cast<ChannelControlBlock*>(base), channel_->num_slots,
                   /*queue_arena_size=*/0);
  if (view.Ccb() == nullptr) {
    return false;
  }
  if (!view.Ccb()->free_slots_exhausted.load(std::memory_order_relaxed) &&
      view.FreeSlots().FindFirstSet() >= 0) {
    return true;
  }
  return view.RetiredSlots().FindFirstSet() >= 0;
}

KResult<Publisher::SlotLease> Publisher::get_message_buffer(size_t max_size,
                                                            bool wait) {
  SlotLease lease;
  if (!valid() || !channel_->ccb.vnode || channel_->buffers.empty()) {
    return kerr_t<SlotLease>(KError::Inval);
  }
  size_t need =
      max_size == 0 ? static_cast<size_t>(channel_->slot_size) : max_size;
  if (pending_slot_id_ >= 0) {
    if (need <= pending_capacity_ && pending_payload_ != nullptr) {
      lease.payload = pending_payload_;
      lease.capacity = pending_capacity_;
      lease.slot_id = pending_slot_id_;
      lease.buffer_index = pending_buffer_index_;
      return lease;
    }
    cancel_publish();
  }
  if (need > static_cast<size_t>(channel_->slot_size)) {
    if (channel_->fixed_size || table_ == nullptr) {
      return kerr_t<SlotLease>(KError::Inval);
    }
    int64_t want = channel_->slot_size < 1 ? 1 : channel_->slot_size;
    while (static_cast<size_t>(want) < need) {
      want = ExpandSlotSize(want);
    }
    if (channel_->max_slot_size > 0 && want > channel_->max_slot_size) {
      want = channel_->max_slot_size;
    }
    if (static_cast<size_t>(want) < need) {
      return kerr_t<SlotLease>(KError::Inval);
    }
    if (auto st = table_->resize_channel(channel_.get(), want); !st) {
      return kerr_t<SlotLease>(st.error());
    }
  }
  const int buf_index = static_cast<int>(channel_->buffers.size() - 1);
  const int64_t buf_slot = channel_->buffer_slot_sizes[buf_index];
  ShmMem ccb_mem{channel_->ccb.vnode.get()};
  ShmMem buf_mem{channel_->buffers[buf_index].vnode.get()};
  KError wait_err = KError::Ok;
  bool give_up = false;
  auto wait_slot = [&]() -> bool {
    if (!wait || !reliable_) {
      give_up = true;
      return false;
    }
    if (auto st = wait_peer(user_poll_efd(channel_.get(), publisher_id_, true));
        !st) {
      wait_err = st.error();
      give_up = true;
      return false;
    }
    return true;
  };
  const ChannelCounters* counters =
      table_ != nullptr ? table_->counters_for(channel_.get()) : nullptr;
  const int32_t prefix_size =
      ChannelPrefixSize(channel_->checksum_size, channel_->metadata_size);
  ops::ClaimResult cr =
      ops::claim_slot(ccb_mem, buf_mem, buf_index, buf_slot, need, reliable_,
                      wait_slot, publisher_id_, counters, prefix_size);
  if (!cr.ok) {
    if (wait_err != KError::Ok) {
      return kerr_t<SlotLease>(wait_err);
    }
    if (cr.error != nullptr && std::strcmp(cr.error, "no subscribers") == 0) {
      return kerr_t<SlotLease>(KError::Again);
    }
    if (give_up) {
      return kerr_t<SlotLease>(KError::Again);
    }
    return kerr_t<SlotLease>(KError::Fault);
  }
  if (cr.payload == nullptr) {
    ops::abandon_slot(ccb_mem, cr.slot_id, publisher_id_);
    return kerr_t<SlotLease>(KError::Fault);
  }
  pending_slot_id_ = cr.slot_id;
  pending_buffer_index_ = cr.buffer_index;
  pending_payload_ = cr.payload;
  pending_capacity_ = cr.capacity;
  lease.payload = cr.payload;
  lease.capacity = cr.capacity;
  lease.slot_id = cr.slot_id;
  lease.buffer_index = cr.buffer_index;
  return lease;
}

KResult<uint64_t> Publisher::publish_message(size_t len) {
  if (!valid() || pending_slot_id_ < 0 || pending_payload_ == nullptr ||
      !channel_->ccb.vnode) {
    return kerr_t<uint64_t>(KError::Inval);
  }
  if (len > pending_capacity_) {
    return kerr_t<uint64_t>(KError::Inval);
  }
  const int buf_index = pending_buffer_index_;
  const int64_t buf_slot = channel_->buffer_slot_sizes[buf_index];
  ShmMem ccb_mem{channel_->ccb.vnode.get()};
  ShmMem buf_mem{channel_->buffers[buf_index].vnode.get()};
  auto wake_subs = [&]() {
    for (auto& sub : channel_->subs) {
      wake_efd(sub.trigger);
    }
  };
  const int32_t prefix_size =
      ChannelPrefixSize(channel_->checksum_size, channel_->metadata_size);
  ops::PublishResult pr = ops::commit_slot(
      ccb_mem, buf_mem, buf_index, buf_slot, pending_slot_id_, len,
      pending_payload_, channel_->checksum_size, channel_->metadata_size,
      wake_subs, publisher_id_, /*is_activation=*/false, prefix_size);
  pending_slot_id_ = -1;
  pending_buffer_index_ = -1;
  pending_payload_ = nullptr;
  pending_capacity_ = 0;
  if (!pr.ok) {
    return kerr_t<uint64_t>(KError::Fault);
  }
  if (pr.retired_slot_id >= 0) {
    notify_slot_retired(channel_.get(), pr.retired_slot_id);
  }
  return pr.ordinal;
}

KResult<uint64_t> Publisher::publish(const void* data, size_t len) {
  if (!valid() || data == nullptr || !channel_->ccb.vnode ||
      channel_->buffers.empty()) {
    return kerr_t<uint64_t>(KError::Inval);
  }
  cancel_publish();

  /* Auto-grow when the message exceeds the current slot size. */
  if (len > static_cast<size_t>(channel_->slot_size)) {
    if (channel_->fixed_size || table_ == nullptr) {
      return kerr_t<uint64_t>(KError::Inval);
    }
    int64_t want = channel_->slot_size;
    if (want < 1) {
      want = 1;
    }
    while (static_cast<size_t>(want) < len) {
      want = ExpandSlotSize(want);
    }
    if (channel_->max_slot_size > 0 && want > channel_->max_slot_size) {
      want = channel_->max_slot_size;
    }
    if (static_cast<size_t>(want) < len) {
      return kerr_t<uint64_t>(KError::Inval);
    }
    if (auto st = table_->resize_channel(channel_.get(), want); !st) {
      return kerr_t<uint64_t>(st.error());
    }
  }

  const int buf_index = static_cast<int>(channel_->buffers.size() - 1);
  const int64_t buf_slot = channel_->buffer_slot_sizes[buf_index];
  ShmMem ccb_mem{channel_->ccb.vnode.get()};
  ShmMem buf_mem{channel_->buffers[buf_index].vnode.get()};
  KError wait_err = KError::Ok;
  bool give_up = false;

  auto wait_slot = [&]() -> bool {
    if (!reliable_) {
      give_up = true;
      return false;
    }
    if (auto st = wait_peer(user_poll_efd(channel_.get(), publisher_id_, true));
        !st) {
      wait_err = st.error();
      give_up = true;
      return false;
    }
    return true;
  };
  auto wake_subs = [&]() {
    for (auto& sub : channel_->subs) {
      wake_efd(sub.trigger);
    }
  };

  const ChannelCounters* counters =
      table_ != nullptr ? table_->counters_for(channel_.get()) : nullptr;
  const int32_t prefix_size =
      ChannelPrefixSize(channel_->checksum_size, channel_->metadata_size);
  ops::PublishResult pr = ops::publish(
      ccb_mem, buf_mem, buf_index, buf_slot, data, len, reliable_,
      channel_->checksum_size, channel_->metadata_size, wait_slot, wake_subs,
      publisher_id_, counters, prefix_size);
  if (!pr.ok) {
    if (wait_err != KError::Ok) {
      return kerr_t<uint64_t>(wait_err);
    }
    if (pr.error != nullptr &&
        std::strcmp(pr.error, "no subscribers") == 0) {
      return kerr_t<uint64_t>(KError::Again);
    }
    if (give_up && !reliable_) {
      return kerr_t<uint64_t>(KError::Again);
    }
    if (pr.error != nullptr &&
        (std::strcmp(pr.error, "message too large") == 0 ||
         std::strcmp(pr.error, "bad ccb") == 0)) {
      return kerr_t<uint64_t>(KError::Inval);
    }
    return kerr_t<uint64_t>(KError::Fault);
  }

  if (pr.retired_slot_id >= 0) {
    notify_slot_retired(channel_.get(), pr.retired_slot_id);
  }
  return pr.ordinal;
}

void wake_reliable_pubs(Channel* ch) {
  if (ch == nullptr) {
    return;
  }
  for (auto& pub : ch->pubs) {
    if (pub.reliable) {
      wake_efd(pub.trigger);
    }
  }
}

KStatus Subscriber::release_message(const Message& msg) {
  int slot_id = msg.slot_id >= 0 ? msg.slot_id : held_slot_id_;
  if (slot_id < 0) {
    return kok();
  }
  if (channel_ == nullptr || !channel_->ccb.vnode) {
    return kerr(KError::Inval);
  }
  ShmMem ccb_mem{channel_->ccb.vnode.get()};
  ops::ReleaseResult rel = ops::release_slot(ccb_mem, slot_id, subscriber_id_, reliable_);
  if (held_slot_id_ == slot_id) {
    held_slot_id_ = -1;
  }
  if (!rel.ok) {
    return kerr(KError::Fault);
  }
  if (rel.retired) {
    wake_reliable_pubs(channel_.get());
    notify_slot_retired(channel_.get(), rel.retired_slot_id);
  }
  return kok();
}

KStatus Subscriber::skip_existing() {
  if (channel_ == nullptr || subscriber_id_ < 0) {
    return kerr(KError::Inval);
  }
  if (!channel_->ccb.vnode || channel_->buffers.empty()) {
    return kok();
  }
  ShmMem ccb_mem{channel_->ccb.vnode.get()};
  ChannelView view = ops::make_view(ccb_mem);
  if (view.Ccb() == nullptr) {
    return kerr(KError::Inval);
  }
  BitsetView available = view.AvailableSlots(subscriber_id_);
  std::vector<ops::VisibleSlot> snapshot;
  ops::collect_visible_slots(view, available, &snapshot);
  for (const ops::VisibleSlot& s : snapshot) {
    MessageSlot* slot = view.Slot(s.slot_id);
    if (!SkipUnreadMessage(view, slot, subscriber_id_, reliable_, s.ordinal,
                           s.vchan_id)) {
      available.Clear(s.slot_id);
    }
  }
  available.Traverse([&](int slot_id) { available.Clear(slot_id); });
  if (reliable_) {
    wake_reliable_pubs(channel_.get());
  }
  return kok();
}

KResult<Subscriber::Message> Subscriber::read_message(bool wait) {
  Message out;
  if (channel_ == nullptr || subscriber_id_ < 0) {
    return kerr_t<Message>(KError::Inval);
  }
  if (subscriber_id_ >= kDaveOsMaxSlotOwners) {
    return kerr_t<Message>(KError::Inval);
  }
  if (held_slot_id_ >= 0) {
    Message held;
    held.slot_id = held_slot_id_;
    (void)release_message(held);
  }

  for (;;) {
    if (channel_->ccb.vnode && !channel_->buffers.empty()) {
      break;
    }
    if (!wait) {
      return kerr_t<Message>(KError::Again);
    }
    if (auto st = wait_peer(user_poll_efd(channel_.get(), subscriber_id_, false));
        !st) {
      return kerr_t<Message>(st.error());
    }
  }

  ShmMem ccb_mem{channel_->ccb.vnode.get()};
  KError wait_err = KError::Ok;
  bool give_up = false;

  auto pick = [&](int buf_index, int64_t* slot_size, ShmMem* mem) -> bool {
    if (buf_index < 0 ||
        buf_index >= static_cast<int>(channel_->buffers.size()) ||
        mem == nullptr || slot_size == nullptr) {
      return false;
    }
    *slot_size = channel_->buffer_slot_sizes[buf_index];
    mem->vn = channel_->buffers[buf_index].vnode.get();
    return mem->vn != nullptr;
  };

  auto wait_msg = [&]() -> bool {
    if (!wait) {
      give_up = true;
      return false;
    }
    if (auto st = wait_peer(user_poll_efd(channel_.get(), subscriber_id_, false));
        !st) {
      wait_err = st.error();
      give_up = true;
      return false;
    }
    return true;
  };

  ops::ReadOptions ropts;
  ropts.reliable = reliable_;
  ropts.prefix_size =
      ChannelPrefixSize(channel_->checksum_size, channel_->metadata_size);
  ops::TakenMessage t =
      ops::take_next(ccb_mem, pick, subscriber_id_, wait_msg, ropts);
  if (reliable_) {
    wake_reliable_pubs(channel_.get());
  }
  if (t.checksum_error && t.slot_id >= 0) {
    ops::ReleaseResult rel = ops::release_slot(ccb_mem, t.slot_id, subscriber_id_, reliable_);
    if (rel.retired) {
      wake_reliable_pubs(channel_.get());
      notify_slot_retired(channel_.get(), rel.retired_slot_id);
    }
    return kerr_t<Message>(KError::Fault);
  }
  if (!t.ok) {
    if (t.slot_id >= 0) {
      ops::ReleaseResult rel = ops::release_slot(ccb_mem, t.slot_id, subscriber_id_, reliable_);
      if (rel.retired) {
        wake_reliable_pubs(channel_.get());
        notify_slot_retired(channel_.get(), rel.retired_slot_id);
      }
    }
    if (wait_err != KError::Ok) {
      return kerr_t<Message>(wait_err);
    }
    if (give_up) {
      return kerr_t<Message>(KError::Again);
    }
    return kerr_t<Message>(KError::Fault);
  }
  if (t.payload == nullptr && t.length > 0) {
    ops::ReleaseResult rel = ops::release_slot(ccb_mem, t.slot_id, subscriber_id_, reliable_);
    if (rel.retired) {
      wake_reliable_pubs(channel_.get());
      notify_slot_retired(channel_.get(), rel.retired_slot_id);
    }
    return kerr_t<Message>(KError::Fault);
  }
  held_slot_id_ = t.slot_id;
  out.buffer = t.payload;
  out.length = t.length;
  out.ordinal = t.ordinal;
  out.slot_id = t.slot_id;
  out.buffer_index = t.buffer_index;
  return out;
}

KStatus Publisher::activate() {
  if (!reliable_ || channel_ == nullptr || !channel_->ccb.vnode ||
      channel_->buffers.empty()) {
    return kok();
  }
  const int buf_index = static_cast<int>(channel_->buffers.size() - 1);
  const int64_t buf_slot = channel_->buffer_slot_sizes[buf_index];
  ShmMem ccb_mem{channel_->ccb.vnode.get()};
  ShmMem buf_mem{channel_->buffers[buf_index].vnode.get()};
  auto wait_slot = []() { return false; };
  auto wake_subs = [&]() {
    for (auto& sub : channel_->subs) {
      wake_efd(sub.trigger);
    }
  };
  const ChannelCounters* counters =
      table_ != nullptr ? table_->counters_for(channel_.get()) : nullptr;
  const int32_t prefix_size =
      ChannelPrefixSize(channel_->checksum_size, channel_->metadata_size);
  ops::PublishResult pr = ops::activate_publisher(
      ccb_mem, buf_mem, buf_index, buf_slot, /*reliable=*/true,
      channel_->checksum_size, channel_->metadata_size, wait_slot, wake_subs,
      publisher_id_, counters, prefix_size);
  if (!pr.ok) {
    return kerr(KError::Fault);
  }
  if (pr.retired_slot_id >= 0) {
    notify_slot_retired(channel_.get(), pr.retired_slot_id);
  }
  return kok();
}

KResult<size_t> Subscriber::read(void* out, size_t cap, bool wait) {
  if (out == nullptr) {
    return kerr_t<size_t>(KError::Inval);
  }
  auto msg = read_message(wait);
  if (!msg) {
    return kerr_t<size_t>(msg.error());
  }
  size_t copy = msg->length > cap ? cap : msg->length;
  if (copy > 0 && msg->buffer != nullptr) {
    std::memcpy(out, msg->buffer, copy);
  }
  size_t len = msg->length;
  if (auto st = release_message(*msg); !st) {
    return kerr_t<size_t>(st.error());
  }
  return len;
}

}  // namespace subspace
