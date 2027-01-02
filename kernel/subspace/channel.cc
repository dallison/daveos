#include "subspace/channel.h"

#include "device.h"
#include "eventfd.h"
#include "file.h"
#include "pipe.h"
#include "pmm.h"
#include "vfs.h"

#include <cstdio>
#include <cstring>
#include <new>

namespace subspace {

namespace {

void unlink_shm(const char* path_suffix) {
  char path[VFS_NAME_MAX];
  std::snprintf(path, sizeof(path), "/dev/shm/%s", path_suffix);
  (void)vfs.unlink(path, nullptr);
}

int alloc_user_id(const std::vector<ChannelUser>& users) {
  bool used[kDaveOsMaxSlotOwners] = {};
  for (const auto& u : users) {
    if (u.id >= 0 && u.id < kDaveOsMaxSlotOwners) {
      used[u.id] = true;
    }
  }
  for (int i = 0; i < kDaveOsMaxSlotOwners; i++) {
    if (!used[i]) {
      return i;
    }
  }
  return -1;
}

/* Unreliable capacity: sum(pub leases) + sum(sub active) <= num_slots - 1. */
int channel_slot_budget(const Channel* ch) {
  int need = 0;
  for (const auto& p : ch->pubs) {
    need += p.max_outstanding_slot_leases > 0 ? p.max_outstanding_slot_leases
                                             : 1;
  }
  for (const auto& s : ch->subs) {
    need += s.max_active_messages > 0 ? s.max_active_messages : 1;
  }
  return need;
}

bool channel_budget_allows(const Channel* ch, int extra) {
  if (ch == nullptr || ch->num_slots <= 1) {
    return true; /* no ring yet, or too small to enforce */
  }
  return channel_slot_budget(ch) + extra <= ch->num_slots - 1;
}

ChannelView channel_view(const Channel* ch) {
  if (ch == nullptr || !ch->ccb.vnode || ch->num_slots < 1) {
    return ChannelView();
  }
  const size_t bytes = CcbSizeBytes(ch->num_slots);
  void* base = shm_kptr(ch->ccb.vnode.get(), 0, bytes);
  if (base == nullptr) {
    return ChannelView();
  }
  return ChannelView(static_cast<ChannelControlBlock*>(base), ch->num_slots,
                     /*queue_arena_size=*/0);
}

/* Record every message still in the ring for a subscriber that just joined.
 * Matches upstream Channel::SeedAvailableSlotQueue: a late kReadNext then
 * sees the current messages, including retired slots whose payloads have
 * not been reused. DaveOS provisions no subscriber queue, so the available
 * bitset is the delivery record. */
InPlaceAtomicBitset* available_bits(ChannelControlBlock* ccb, int num_slots,
                                   int sub_id) {
  return reinterpret_cast<InPlaceAtomicBitset*>(
      reinterpret_cast<char*>(ccb) + AvailableSlotsOffset(num_slots, sub_id));
}

void seed_available_slots(ChannelView view, int sub_id, int vchan_id) {
  BitsetView bits = view.AvailableSlots(sub_id);
  uint64_t last_ordinal = 0;
  for (;;) {
    MessageSlot* best = nullptr;
    for (int i = 0; i < view.NumSlots(); i++) {
      MessageSlot* slot = view.Slot(i);
      const uint64_t ordinal = slot->ordinal.load(std::memory_order_relaxed);
      const int buffer_index =
          slot->buffer_index.load(std::memory_order_relaxed);
      if (ordinal == 0 || buffer_index == -1) {
        continue;
      }
      if (!VirtualChannelsMatch(
              vchan_id, slot->vchan_id.load(std::memory_order_relaxed))) {
        continue;
      }
      if (ordinal <= last_ordinal) {
        continue;
      }
      if (best == nullptr ||
          ordinal < best->ordinal.load(std::memory_order_relaxed)) {
        best = slot;
      }
    }
    if (best == nullptr) {
      return;
    }
    bits.Set(best->id);
    last_ordinal = best->ordinal.load(std::memory_order_relaxed);
  }
}

void set_subscriber_attached(Channel* ch, int sub_id, bool on, bool reliable) {
  if (ch == nullptr || sub_id < 0 || sub_id >= kDaveOsMaxSlotOwners) {
    return;
  }
  ChannelView view = channel_view(ch);
  ChannelControlBlock* ccb = view.Ccb();
  if (ccb == nullptr) {
    return;
  }
  constexpr int k_vchan = -1;
  if (on) {
    const bool was_registered =
        ccb->subscribers.IsSet(static_cast<size_t>(sub_id));
    ccb->sub_vchan_ids[static_cast<size_t>(sub_id)] =
        static_cast<int16_t>(k_vchan);
    if (!was_registered) {
      available_bits(ccb, view.NumSlots(), sub_id)->ClearAll();
      ccb->num_subs.AddSubscriber(k_vchan);
    }
    if (reliable) {
      ccb->reliable_subscribers.SetSeqCst(static_cast<size_t>(sub_id));
    } else {
      ccb->reliable_subscribers.Clear(static_cast<size_t>(sub_id));
    }
    /* Publish membership before seeding, matching upstream: a publisher that
     * snapshots subscribers after this store delivers the new message itself,
     * and the seed scan covers messages already in the ring. */
    ccb->subscribers.SetSeqCst(static_cast<size_t>(sub_id));
    if (!was_registered) {
      seed_available_slots(view, sub_id, k_vchan);
    }
  } else {
    ccb->reliable_subscribers.ClearSeqCst(static_cast<size_t>(sub_id));
    if (ccb->subscribers.ClearWasSet(static_cast<size_t>(sub_id))) {
      ccb->num_subs.RemoveSubscriber(k_vchan);
      ccb->subscriber_cleanup_generation.Increment(k_vchan);
    }
    ccb->sub_vchan_ids[static_cast<size_t>(sub_id)] = -1;
    available_bits(ccb, view.NumSlots(), sub_id)->ClearAll();
  }
}

void wake_reliable_publishers(Channel* ch) {
  if (ch == nullptr) {
    return;
  }
  for (auto& pub : ch->pubs) {
    if (!pub.reliable || !pub.poll) {
      continue;
    }
    if (Device* d = pub.poll->device(); d != nullptr) {
      if (EventFd* e = d->as_eventfd(); e != nullptr) {
        (void)e->try_add(1);
      }
    }
  }
}

}  // namespace

void notify_slot_retired(Channel* ch, int slot_id) {
  if (ch == nullptr || slot_id < 0) {
    return;
  }
  const int32_t id = static_cast<int32_t>(slot_id);
  for (auto& pub : ch->pubs) {
    if (!pub.retirement_write) {
      continue;
    }
    Device* d = pub.retirement_write->device();
    if (d == nullptr || !d->pipe_write_end()) {
      continue;
    }
    if (Pipe* p = d->as_pipe(); p != nullptr) {
      (void)p->try_write_kernel(&id, sizeof(id));
    }
  }
}

KStatus ChannelTable::init_scb() {
  MutexGuard g(lock_);
  if (scb_ready_) {
    return kok();
  }
  char name[64];
  std::snprintf(name, sizeof(name), "subspace.%llx.scb",
                static_cast<unsigned long long>(session_id_));
  /* Contiguous: ScbSizeBytes spans multiple pages at raised channel caps. */
  auto scb = shm_create(name, ScbSizeBytes(), /*contiguous=*/true);
  if (!scb) {
    return kerr(scb.error());
  }
  void* mapped = shm_kptr(scb->vnode.get(), 0, ScbSizeBytes());
  if (mapped == nullptr) {
    return kerr(KError::Nomem);
  }
  std::memset(mapped, 0, ScbSizeBytes());
  scb_ = *scb;
  scb_ready_ = true;
  return kok();
}

ChannelCounters* ChannelTable::counters_for(Channel* ch) {
  if (ch->socket_owned) {
    return &ch->socket_counters;
  }
  const int channel_id = ch->channel_id;
  if (!scb_ready_ || channel_id < 0 || channel_id >= kMaxChannels) {
    return nullptr;
  }
  void* mapped = shm_kptr(scb_.vnode.get(), 0, ScbSizeBytes());
  if (mapped == nullptr) {
    return nullptr;
  }
  return &static_cast<SystemControlBlock*>(mapped)->counters[channel_id];
}

void ChannelTable::record_update(Channel* ch, bool is_pub, bool add,
                                 bool reliable) {
  if (ch == nullptr) {
    return;
  }
  ChannelCounters* counters = counters_for(ch);
  if (counters == nullptr) {
    return;
  }
  const int inc = add ? 1 : -1;
  if (is_pub) {
    counters->num_pub_updates =
        static_cast<uint16_t>(counters->num_pub_updates + 1);
    counters->num_pubs =
        static_cast<uint16_t>(static_cast<int>(counters->num_pubs) + inc);
    if (reliable) {
      counters->num_reliable_pubs = static_cast<uint16_t>(
          static_cast<int>(counters->num_reliable_pubs) + inc);
    }
  } else {
    counters->num_sub_updates =
        static_cast<uint16_t>(counters->num_sub_updates + 1);
    counters->num_subs =
        static_cast<uint16_t>(static_cast<int>(counters->num_subs) + inc);
    if (reliable) {
      counters->num_reliable_subs = static_cast<uint16_t>(
          static_cast<int>(counters->num_reliable_subs) + inc);
    }
  }
}

KResult<KRefPtr<File>> ChannelTable::make_eventfd() {
  auto efd = EventFd::create(0, 0);
  if (!efd) {
    return kerr_t<KRefPtr<File>>(KError::Nomem);
  }
  auto f = File::open_eventfd(std::move(efd));
  if (!f) {
    return kerr_t<KRefPtr<File>>(KError::Nomem);
  }
  return f;
}

KStatus ChannelTable::allocate_channel_memory(Channel* ch) {
  char name[96];
  const size_t ccb_bytes = CcbSizeBytes(ch->num_slots);
  std::snprintf(name, sizeof(name), "subspace.%llx.%d.ccb",
                static_cast<unsigned long long>(session_id_), ch->channel_id);
  /* Contiguous pages so ChannelView / lock-free ops see one CCB mapping. */
  auto ccb = shm_create(name, ccb_bytes, /*contiguous=*/true, ch->socket_owned);
  if (!ccb) {
    return kerr(ccb.error());
  }

  void* mapped = shm_kptr(ccb->vnode.get(), 0, ccb_bytes);
  if (mapped == nullptr) {
    return kerr(KError::Nomem);
  }
  InitCcb(mapped, ccb_bytes, ch->name.c_str(), ch->num_slots,
          static_cast<int32_t>(ch->slot_size));
  ch->ccb = *ccb;
  for (const auto& sub : ch->subs) {
    set_subscriber_attached(ch, sub.id, true, sub.reliable);
    /* Wake subscriber-first waiters now that the CCB exists. */
    if (sub.poll) {
      if (Device* d = sub.poll->device(); d != nullptr) {
        if (EventFd* e = d->as_eventfd(); e != nullptr) {
          (void)e->try_add(1);
        }
      }
    }
  }

  std::snprintf(name, sizeof(name), "subspace.%llx.%d.bcb",
                static_cast<unsigned long long>(session_id_), ch->channel_id);
  auto bcb = shm_create(name, BcbSizeBytes(), /*contiguous=*/false,
                        ch->socket_owned);
  if (!bcb) {
    return kerr(bcb.error());
  }
  ch->bcb = *bcb;
  ch->buffers.clear();
  ch->payload_buffers.clear();
  ch->buffer_slot_sizes.clear();
  return attach_buffer(ch, ch->slot_size);
}

KStatus ChannelTable::attach_buffer(Channel* ch, int64_t slot_size) {
  if (ch == nullptr || ch->num_slots < 1 || !ch->bcb.vnode) {
    return kerr(KError::Inval);
  }
  if (static_cast<int>(ch->buffers.size()) >= kDaveOsMaxBuffers) {
    return kerr(KError::Nomem);
  }
  slot_size = AlignedSlotSize(slot_size);
  const int32_t prefix_size =
      ChannelPrefixSize(ch->checksum_size, ch->metadata_size);
  const int buf_index = static_cast<int>(ch->buffers.size());
  char name[96];
  if (ch->use_split_buffers) {
    std::snprintf(name, sizeof(name), "subspace.%llx.%d.pfx%d",
                  static_cast<unsigned long long>(session_id_), ch->channel_id,
                  buf_index);
    auto prefix =
        shm_create(name, PrefixBufferSizeBytes(ch->num_slots, prefix_size));
    if (!prefix) {
      return kerr(prefix.error());
    }
    std::snprintf(name, sizeof(name), "subspace.%llx.%d.pay%d",
                  static_cast<unsigned long long>(session_id_), ch->channel_id,
                  buf_index);
    auto payload =
        shm_create(name, PayloadBufferSizeBytes(slot_size, ch->num_slots));
    if (!payload) {
      return kerr(payload.error());
    }
    ch->buffers.push_back(*prefix);
    ch->payload_buffers.push_back(*payload);
  } else {
    std::snprintf(name, sizeof(name), "subspace.%llx.%d.buf%d",
                  static_cast<unsigned long long>(session_id_), ch->channel_id,
                  buf_index);
    auto buf = shm_create(name, BufferSizeBytes(slot_size, ch->num_slots,
                                               prefix_size),
                          /*contiguous=*/true, ch->socket_owned);
    if (!buf) {
      return kerr(buf.error());
    }
    ch->buffers.push_back(*buf);
  }
  ch->buffer_slot_sizes.push_back(slot_size);

  int32_t refs = 1;
  size_t refs_off = sizeof(int32_t) * static_cast<size_t>(buf_index);
  (void)shm_kwrite(ch->bcb.vnode.get(), refs_off, &refs, sizeof(refs));
  /* BCB size tracks logical contiguous span for slot_size round-trip. */
  uint64_t sz = BufferSizeBytes(slot_size, ch->num_slots, prefix_size);
  size_t sizes_off =
      static_cast<size_t>(kDaveOsMaxBuffers) * sizeof(int32_t) +
      sizeof(uint64_t) * static_cast<size_t>(buf_index);
  (void)shm_kwrite(ch->bcb.vnode.get(), sizes_off, &sz, sizeof(sz));

  if (ChannelView view = channel_view(ch); view.Ccb() != nullptr) {
    view.Ccb()->num_buffers.store(static_cast<int>(ch->buffers.size()),
                                  std::memory_order_release);
    view.Ccb()->buffer_index = static_cast<int>(ch->buffers.size()) - 1;
  }
  return kok();
}

KStatus ChannelTable::resize_channel(Channel* ch, int64_t new_slot_size) {
  if (ch == nullptr) {
    return kerr(KError::Inval);
  }
  MutexGuard g(lock_);
  if (ch->fixed_size) {
    return kerr(KError::Inval);
  }
  new_slot_size = AlignedSlotSize(new_slot_size);
  if (new_slot_size <= ch->slot_size) {
    return kok();
  }
  if (ch->max_slot_size > 0 && new_slot_size > ch->max_slot_size) {
    return kerr(KError::Inval);
  }
  if (!ch->ccb.vnode || ch->buffers.empty()) {
    return kerr(KError::Inval);
  }
  if (auto st = attach_buffer(ch, new_slot_size); !st) {
    return st;
  }
  ch->slot_size = new_slot_size;

  /* Wake peers so they remount buffers / retry publish/read. */
  for (auto& sub : ch->subs) {
    if (sub.poll) {
      if (Device* d = sub.poll->device(); d != nullptr) {
        if (EventFd* e = d->as_eventfd(); e != nullptr) {
          (void)e->try_add(1);
        }
      }
    }
  }
  for (auto& pub : ch->pubs) {
    if (pub.poll) {
      if (Device* d = pub.poll->device(); d != nullptr) {
        if (EventFd* e = d->as_eventfd(); e != nullptr) {
          (void)e->try_add(1);
        }
      }
    }
  }
  return kok();
}

Channel* ChannelTable::find_any(const std::string& name) {
  for (auto& ch : channels_) {
    if (ch->name == name) {
      return ch.get();
    }
  }
  return nullptr;
}

Channel* ChannelTable::find(const std::string& name, bool socket) {
  Channel* ch = find_any(name);
  return ch && ch->socket_owned == socket ? ch : nullptr;
}

KResult<Channel*> ChannelTable::find_or_create(
    const std::string& name, int num_slots, int64_t slot_size, bool reliable,
    const std::vector<uint8_t>& type, bool use_split_buffers,
    int32_t checksum_size, int32_t metadata_size) {
  MutexGuard g(lock_);
  if (!scb_ready_) {
    return kerr_t<Channel*>(KError::Inval);
  }
  if (Channel* existing = find_any(name); existing != nullptr) {
    if (existing->socket_owned) {
      return kerr_t<Channel*>(KError::Acces);
    }
    if (existing->num_slots > 0 &&
        existing->use_split_buffers != use_split_buffers) {
      return kerr_t<Channel*>(KError::Inval);
    }
    if (existing->num_slots == 0 && num_slots > 0) {
      existing->num_slots = num_slots;
      existing->slot_size = slot_size;
      existing->reliable = reliable;
      existing->use_split_buffers = use_split_buffers;
      if (!type.empty()) {
        existing->type = type;
      }
      if (checksum_size > 0) {
        existing->checksum_size = checksum_size;
      }
      if (metadata_size > 0) {
        existing->metadata_size = metadata_size;
      }
      if (auto st = allocate_channel_memory(existing); !st) {
        return kerr_t<Channel*>(st.error());
      }
    }
    return existing;
  }
  if (static_cast<int>(channels_.size()) >= kDaveOsMaxChannels) {
    return kerr_t<Channel*>(KError::Nomem);
  }
  if (num_slots < 0 || slot_size < 0) {
    return kerr_t<Channel*>(KError::Inval);
  }

  auto ch = std::make_shared<Channel>();
  ch->name = name;
  ch->channel_id = next_channel_id_++;
  ch->num_slots = num_slots;
  ch->slot_size = slot_size;
  ch->reliable = reliable;
  ch->use_split_buffers = use_split_buffers;
  ch->type = type;
  if (checksum_size > 0) {
    ch->checksum_size = checksum_size;
  }
  if (metadata_size > 0) {
    ch->metadata_size = metadata_size;
  }
  if (num_slots > 0) {
    if (auto st = allocate_channel_memory(ch.get()); !st) {
      return kerr_t<Channel*>(st.error());
    }
  }
  Channel* raw = ch.get();
  channels_.push_back(std::move(ch));
  return raw;
}

KResult<ChannelUser*> ChannelTable::add_publisher(
    Channel* ch, bool reliable, uint32_t owner_pid, bool notify_retirement,
    int32_t max_outstanding_slot_leases) {
  if (ch == nullptr || ch->socket_owned) {
    return kerr_t<ChannelUser*>(KError::Inval);
  }
  MutexGuard g(lock_);
  int32_t leases =
      max_outstanding_slot_leases > 0 ? max_outstanding_slot_leases : 1;
  if (!channel_budget_allows(ch, leases)) {
    return kerr_t<ChannelUser*>(KError::Nomem);
  }
  int id = alloc_user_id(ch->pubs);
  if (id < 0) {
    return kerr_t<ChannelUser*>(KError::Nomem);
  }
  auto trigger = make_eventfd();
  if (!trigger) {
    return kerr_t<ChannelUser*>(trigger.error());
  }
  ChannelUser u;
  u.id = id;
  u.is_publisher = true;
  u.reliable = reliable;
  u.notify_retirement = notify_retirement;
  u.max_outstanding_slot_leases = leases;
  u.owner_pid = owner_pid;
  u.trigger = *trigger;
  u.poll = u.trigger;
  if (notify_retirement) {
    auto pipe = Pipe::create(512);
    if (!pipe) {
      return kerr_t<ChannelUser*>(KError::Nomem);
    }
    auto rd = File::open_pipe(pipe, false);
    auto wr = File::open_pipe(pipe, true);
    if (!rd || !wr) {
      return kerr_t<ChannelUser*>(KError::Nomem);
    }
    u.retirement_read = rd;
    u.retirement_write = wr;
  }
  ch->pubs.push_back(std::move(u));
  if (reliable) {
    ch->reliable = true;
  }
  record_update(ch, /*is_pub=*/true, /*add=*/true, reliable);
  return &ch->pubs.back();
}

KResult<ChannelUser*> ChannelTable::add_subscriber(
    Channel* ch, bool reliable, uint32_t owner_pid,
    int32_t max_active_messages) {
  if (ch == nullptr || ch->socket_owned) {
    return kerr_t<ChannelUser*>(KError::Inval);
  }
  MutexGuard g(lock_);
  int32_t active = max_active_messages > 0 ? max_active_messages : 1;
  if (!channel_budget_allows(ch, active)) {
    return kerr_t<ChannelUser*>(KError::Nomem);
  }
  int id = alloc_user_id(ch->subs);
  if (id < 0) {
    return kerr_t<ChannelUser*>(KError::Nomem);
  }
  auto trigger = make_eventfd();
  if (!trigger) {
    return kerr_t<ChannelUser*>(trigger.error());
  }
  ChannelUser u;
  u.id = id;
  u.is_publisher = false;
  u.reliable = reliable;
  u.max_active_messages = active;
  u.owner_pid = owner_pid;
  u.trigger = *trigger;
  u.poll = u.trigger;
  ch->subs.push_back(std::move(u));
  set_subscriber_attached(ch, id, true, reliable);
  record_update(ch, /*is_pub=*/false, /*add=*/true, reliable);
  wake_reliable_publishers(ch);
  return &ch->subs.back();
}

static void unlink_channel_files(Channel* ch, uint64_t session_id) {
  char name[96];
  if (ch->ccb.file) {
    std::snprintf(name, sizeof(name), "subspace.%llx.%d.ccb",
                  static_cast<unsigned long long>(session_id), ch->channel_id);
    ch->ccb = {};
    unlink_shm(name);
  }
  if (ch->bcb.file) {
    std::snprintf(name, sizeof(name), "subspace.%llx.%d.bcb",
                  static_cast<unsigned long long>(session_id), ch->channel_id);
    ch->bcb = {};
    unlink_shm(name);
  }
  for (size_t bi = 0; bi < ch->buffers.size(); bi++) {
    if (ch->buffers[bi].file) {
      if (ch->use_split_buffers) {
        std::snprintf(name, sizeof(name), "subspace.%llx.%d.pfx%zu",
                      static_cast<unsigned long long>(session_id),
                      ch->channel_id, bi);
      } else {
        std::snprintf(name, sizeof(name), "subspace.%llx.%d.buf%zu",
                      static_cast<unsigned long long>(session_id),
                      ch->channel_id, bi);
      }
      unlink_shm(name);
    }
  }
  for (size_t bi = 0; bi < ch->payload_buffers.size(); bi++) {
    if (ch->payload_buffers[bi].file) {
      std::snprintf(name, sizeof(name), "subspace.%llx.%d.pay%zu",
                    static_cast<unsigned long long>(session_id),
                    ch->channel_id, bi);
      unlink_shm(name);
    }
  }
}

void ChannelTable::maybe_reap_channel(Channel* ch) {
  if (ch == nullptr || !ch->pubs.empty() || !ch->subs.empty()) {
    return;
  }
  if (!ch->socket_owned) {
    unlink_channel_files(ch, session_id_);
  }
  for (size_t i = 0; i < channels_.size(); i++) {
    if (channels_[i].get() == ch) {
      channels_.erase(channels_.begin() + static_cast<std::ptrdiff_t>(i));
      break;
    }
  }
}

std::shared_ptr<Channel> ChannelTable::find_shared(const Channel* ch) {
  for (auto& owned : channels_) {
    if (owned.get() == ch) {
      return owned;
    }
  }
  return nullptr;
}

bool ChannelTable::has_publisher_for_pid(const Channel* ch,
                                         uint32_t pid) const {
  if (ch == nullptr || pid == 0) {
    return false;
  }
  for (const auto& pub : ch->pubs) {
    if (pub.owner_pid == pid) {
      return true;
    }
  }
  return false;
}

KStatus ChannelTable::remove_publisher(const std::string& name,
                                       int publisher_id, bool socket,
                                       uint32_t caller_pid) {
  MutexGuard g(lock_);
  Channel* ch = find(name, socket);
  if (ch == nullptr) {
    return kerr(KError::NotFound);
  }
  for (size_t i = 0; i < ch->pubs.size(); i++) {
    if (ch->pubs[i].id == publisher_id) {
      if (caller_pid != 0 && ch->pubs[i].owner_pid != caller_pid) {
        return kerr(KError::Perm);
      }
      const bool reliable = ch->pubs[i].reliable;
      record_update(ch, /*is_pub=*/true, /*add=*/false, reliable);
      ch->pubs.erase(ch->pubs.begin() + static_cast<std::ptrdiff_t>(i));
      maybe_reap_channel(ch);
      return kok();
    }
  }
  return kerr(KError::NotFound);
}

KStatus ChannelTable::remove_subscriber(const std::string& name,
                                        int subscriber_id, bool socket,
                                        uint32_t caller_pid) {
  MutexGuard g(lock_);
  Channel* ch = find(name, socket);
  if (ch == nullptr) {
    return kerr(KError::NotFound);
  }
  for (size_t i = 0; i < ch->subs.size(); i++) {
    if (ch->subs[i].id == subscriber_id) {
      if (caller_pid != 0 && ch->subs[i].owner_pid != caller_pid) {
        return kerr(KError::Perm);
      }
      const bool reliable = ch->subs[i].reliable;
      set_subscriber_attached(ch, subscriber_id, false, reliable);
      record_update(ch, /*is_pub=*/false, /*add=*/false, reliable);
      ch->subs.erase(ch->subs.begin() + static_cast<std::ptrdiff_t>(i));
      maybe_reap_channel(ch);
      return kok();
    }
  }
  return kerr(KError::NotFound);
}

void ChannelTable::drop_process(uint32_t pid) {
  if (pid == 0) {
    return;
  }
  MutexGuard g(lock_);
  for (size_t ci = 0; ci < channels_.size();) {
    Channel& ch = *channels_[ci];
    for (size_t i = 0; i < ch.pubs.size();) {
      if (ch.pubs[i].owner_pid == pid) {
        record_update(&ch, /*is_pub=*/true, /*add=*/false, ch.pubs[i].reliable);
        ch.pubs.erase(ch.pubs.begin() + static_cast<std::ptrdiff_t>(i));
      } else {
        i++;
      }
    }
    for (size_t i = 0; i < ch.subs.size();) {
      if (ch.subs[i].owner_pid == pid) {
        record_update(&ch, /*is_pub=*/false, /*add=*/false, ch.subs[i].reliable);
        set_subscriber_attached(&ch, ch.subs[i].id, false, ch.subs[i].reliable);
        ch.subs.erase(ch.subs.begin() + static_cast<std::ptrdiff_t>(i));
      } else {
        i++;
      }
    }
    if (ch.pubs.empty() && ch.subs.empty()) {
      maybe_reap_channel(&ch);
      continue;
    }
    ci++;
  }
}

void ChannelTable::snapshot_info(const std::string& name_filter,
                                 std::vector<ChannelInfo>* out) {
  if (out == nullptr) {
    return;
  }
  out->clear();
  MutexGuard g(lock_);
  for (auto& chp : channels_) {
    Channel& ch = *chp;
    if (!name_filter.empty() && ch.name != name_filter) {
      continue;
    }
    ChannelInfo info;
    info.name = ch.name;
    info.channel_id = ch.channel_id;
    info.slot_size = ch.slot_size;
    info.num_slots = ch.num_slots;
    info.type = ch.type;
    info.num_pubs = static_cast<int32_t>(ch.pubs.size());
    info.num_subs = static_cast<int32_t>(ch.subs.size());
    info.is_reliable = ch.reliable;
    info.is_local = true;
    out->push_back(std::move(info));
  }
}

void ChannelTable::snapshot_stats(const std::string& name_filter,
                                  std::vector<ChannelStats>* out) {
  if (out == nullptr) {
    return;
  }
  out->clear();
  MutexGuard g(lock_);
  for (auto& chp : channels_) {
    Channel& ch = *chp;
    if (!name_filter.empty() && ch.name != name_filter) {
      continue;
    }
    ChannelStats st;
    st.name = ch.name;
    // Both kernel and userland publishers update the shared control block.
    if (const auto* ccb = channel_view(&ch).Ccb()) {
      st.total_messages = ccb->total_messages.load(std::memory_order_acquire);
      st.total_bytes = ccb->total_bytes.load(std::memory_order_relaxed);
      st.total_drops = ccb->total_drops.load(std::memory_order_relaxed);
      st.max_message_size = ccb->max_message_size.load(std::memory_order_relaxed);
    }
    st.slot_size = ch.slot_size;
    st.num_slots = ch.num_slots;
    st.num_pubs = static_cast<int32_t>(ch.pubs.size());
    st.num_subs = static_cast<int32_t>(ch.subs.size());
    out->push_back(std::move(st));
  }
}

KStatus ChannelTable::replace_geometry(const std::string& name, int num_slots,
                                      int64_t slot_size, bool socket) {
  MutexGuard g(lock_);
  Channel* ch = find(name, socket);
  if (ch == nullptr || !ch->ccb.vnode) {
    return kerr(KError::NotFound);
  }
  if (num_slots < 1 || slot_size < 1) {
    return kerr(KError::Inval);
  }
  slot_size = AlignedSlotSize(slot_size);
  const int old_slots = ch->num_slots;
  const int64_t old_size = ch->slot_size;
  ch->num_slots = num_slots;
  ch->slot_size = slot_size;
  if (auto st = allocate_channel_memory(ch); !st) {
    ch->num_slots = old_slots;
    ch->slot_size = old_size;
    return st;
  }
  return kok();
}

KResult<Publisher> ChannelTable::create_publisher(const std::string& name,
                                                  int num_slots,
                                                  int64_t slot_size,
                                                  bool reliable, bool socket) {
  /* Inline find_or_create + add_publisher under one lock (Mutex is
   * non-recursive). */
  MutexGuard g(lock_);
  if (!scb_ready_) {
    return kerr_t<Publisher>(KError::Inval);
  }
  if (num_slots < 1 || slot_size < 0) {
    return kerr_t<Publisher>(KError::Inval);
  }
  Channel* ch = find_any(name);
  /* A public channel (including a subscriber-first placeholder) may have
   * claimed this name first. Never promote or attach a socket to it. */
  if (ch && (ch->socket_owned != socket || (socket && !ch->pubs.empty()))) {
    return kerr_t<Publisher>(KError::Exist);
  }
  if (ch == nullptr) {
    if (static_cast<int>(channels_.size()) >= kDaveOsMaxChannels) {
      return kerr_t<Publisher>(KError::Nomem);
    }
    auto owned = std::make_shared<Channel>();
    owned->name = name;
    owned->socket_owned = socket;
    owned->channel_id = next_channel_id_++;
    owned->num_slots = num_slots;
    owned->slot_size = slot_size;
    owned->reliable = reliable;
    if (auto st = allocate_channel_memory(owned.get()); !st) {
      return kerr_t<Publisher>(st.error());
    }
    ch = owned.get();
    channels_.push_back(std::move(owned));
  } else if (ch->num_slots == 0) {
    ch->num_slots = num_slots;
    ch->slot_size = slot_size;
    ch->reliable = reliable;
    if (auto st = allocate_channel_memory(ch); !st) {
      return kerr_t<Publisher>(st.error());
    }
  }
  int id = alloc_user_id(ch->pubs);
  if (id < 0) {
    return kerr_t<Publisher>(KError::Nomem);
  }
  auto trigger = make_eventfd();
  if (!trigger) {
    maybe_reap_channel(ch);
    return kerr_t<Publisher>(trigger.error());
  }
  ChannelUser u;
  u.id = id;
  u.is_publisher = true;
  u.reliable = reliable;
  u.owner_pid = 0;
  u.trigger = *trigger;
  u.poll = u.trigger;
  ch->pubs.push_back(std::move(u));
  if (reliable) {
    ch->reliable = true;
  }
  record_update(ch, /*is_pub=*/true, /*add=*/true, reliable);
  if (!ch->ccb.vnode) {
    return kerr_t<Publisher>(KError::Inval);
  }
  Publisher pub;
  pub.channel_ = find_shared(ch);
  pub.table_ = this;
  pub.publisher_id_ = id;
  pub.reliable_ = reliable;
  if (reliable) {
    if (auto st = pub.activate(); !st) {
      ch->pubs.pop_back();
      record_update(ch, /*is_pub=*/true, /*add=*/false, reliable);
      maybe_reap_channel(ch);
      return kerr_t<Publisher>(st.error());
    }
  }
  return pub;
}

KResult<Subscriber> ChannelTable::create_subscriber(const std::string& name,
                                                    bool reliable, bool socket) {
  MutexGuard g(lock_);
  if (!scb_ready_) {
    return kerr_t<Subscriber>(KError::Inval);
  }
  Channel* ch = find_any(name);
  if ((ch && ch->socket_owned != socket) || (!ch && socket)) {
    return kerr_t<Subscriber>(KError::Acces);
  }
  if (ch == nullptr) {
    if (static_cast<int>(channels_.size()) >= kDaveOsMaxChannels) {
      return kerr_t<Subscriber>(KError::Nomem);
    }
    auto owned = std::make_shared<Channel>();
    owned->name = name;
    owned->channel_id = next_channel_id_++;
    owned->num_slots = 0;
    owned->slot_size = 0;
    owned->reliable = reliable;
    ch = owned.get();
    channels_.push_back(std::move(owned));
  }
  int id = alloc_user_id(ch->subs);
  if (id < 0) {
    return kerr_t<Subscriber>(KError::Nomem);
  }
  auto trigger = make_eventfd();
  if (!trigger) {
    return kerr_t<Subscriber>(trigger.error());
  }
  ChannelUser u;
  u.id = id;
  u.is_publisher = false;
  u.reliable = reliable;
  u.owner_pid = 0;
  u.trigger = *trigger;
  u.poll = u.trigger;
  ch->subs.push_back(std::move(u));
  set_subscriber_attached(ch, id, true, reliable);
  record_update(ch, /*is_pub=*/false, /*add=*/true, reliable);
  wake_reliable_publishers(ch);

  Subscriber sub;
  sub.channel_ = find_shared(ch);
  sub.table_ = this;
  sub.subscriber_id_ = id;
  sub.reliable_ = reliable;
  return sub;
}

}  // namespace subspace
