#include "subspace/channel.h"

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

void set_active_sub_bit(Channel* ch, int sub_id, bool on) {
  if (ch == nullptr || !ch->ccb.vnode || sub_id < 0 ||
      sub_id >= kDaveOsMaxSlotOwners) {
    return;
  }
  const size_t off = offsetof(ChannelControlBlock, active_subscribers);
  void* page0 = ch->ccb.vnode->shm_page(0);
  if (page0 == nullptr || off + sizeof(uint64_t) > PAGE_SIZE) {
    return;
  }
  auto* atom = reinterpret_cast<std::atomic<uint64_t>*>(
      static_cast<uint8_t*>(page0) + off);
  if (on) {
    atom->fetch_or(uint64_t{1} << sub_id, std::memory_order_release);
  } else {
    atom->fetch_and(~(uint64_t{1} << sub_id), std::memory_order_release);
  }
}

}  // namespace

ChannelControlBlock* ChannelTable::ccb_base(Channel* ch) {
  if (ch == nullptr || !ch->ccb.vnode) {
    return nullptr;
  }
  return static_cast<ChannelControlBlock*>(
      shm_kbase(ch->ccb.vnode.get(), ch->ccb.size));
}

KStatus ChannelTable::init_scb() {
  MutexGuard g(lock_);
  if (scb_ready_) {
    return kok();
  }
  char name[64];
  std::snprintf(name, sizeof(name), "subspace.%llx.scb",
                static_cast<unsigned long long>(session_id_));
  auto scb = shm_create(name, ScbSizeBytes());
  if (!scb) {
    return kerr(scb.error());
  }
  scb_ = *scb;
  scb_ready_ = true;
  return kok();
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
  /* Kernel publishers map the CCB as one page; keep that invariant. */
  if (ccb_bytes > PAGE_SIZE) {
    return kerr(KError::Inval);
  }
  std::snprintf(name, sizeof(name), "subspace.%llx.%d.ccb",
                static_cast<unsigned long long>(session_id_), ch->channel_id);
  auto ccb = shm_create(name, ccb_bytes);
  if (!ccb) {
    return kerr(ccb.error());
  }

  void* page0 = ccb->vnode->shm_page(0);
  if (page0 == nullptr) {
    return kerr(KError::Nomem);
  }
  InitCcb(page0, ccb_bytes, ch->name.c_str(), ch->num_slots,
          static_cast<int32_t>(ch->slot_size));
  ch->ccb = *ccb;
  for (const auto& sub : ch->subs) {
    set_active_sub_bit(ch, sub.id, true);
  }

  std::snprintf(name, sizeof(name), "subspace.%llx.%d.bcb",
                static_cast<unsigned long long>(session_id_), ch->channel_id);
  auto bcb = shm_create(name, BcbSizeBytes());
  if (!bcb) {
    return kerr(bcb.error());
  }
  ch->bcb = *bcb;

  std::snprintf(name, sizeof(name), "subspace.%llx.%d.buf0",
                static_cast<unsigned long long>(session_id_), ch->channel_id);
  auto buf =
      shm_create(name, BufferSizeBytes(ch->slot_size, ch->num_slots));
  if (!buf) {
    return kerr(buf.error());
  }
  ch->buffer = *buf;

  int32_t refs0 = 1;
  (void)shm_kwrite(ch->bcb.vnode.get(), 0, &refs0, sizeof(refs0));
  uint64_t sz = ch->buffer.size;
  size_t sizes_off =
      static_cast<size_t>(kDaveOsMaxBuffers) * sizeof(int32_t);
  (void)shm_kwrite(ch->bcb.vnode.get(), sizes_off, &sz, sizeof(sz));

  return kok();
}

Channel* ChannelTable::find(const std::string& name) {
  for (auto& ch : channels_) {
    if (ch->name == name) {
      return ch.get();
    }
  }
  return nullptr;
}

KResult<Channel*> ChannelTable::find_or_create(
    const std::string& name, int num_slots, int64_t slot_size, bool reliable,
    const std::vector<uint8_t>& type) {
  MutexGuard g(lock_);
  if (!scb_ready_) {
    return kerr_t<Channel*>(KError::Inval);
  }
  if (Channel* existing = find(name); existing != nullptr) {
    if (existing->num_slots == 0 && num_slots > 0) {
      existing->num_slots = num_slots;
      existing->slot_size = slot_size;
      existing->reliable = reliable;
      if (!type.empty()) {
        existing->type = type;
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

  auto ch = std::make_unique<Channel>();
  ch->name = name;
  ch->channel_id = next_channel_id_++;
  ch->num_slots = num_slots;
  ch->slot_size = slot_size;
  ch->reliable = reliable;
  ch->type = type;
  if (num_slots > 0) {
    if (auto st = allocate_channel_memory(ch.get()); !st) {
      return kerr_t<Channel*>(st.error());
    }
  }
  Channel* raw = ch.get();
  channels_.push_back(std::move(ch));
  return raw;
}

KResult<ChannelUser*> ChannelTable::add_publisher(Channel* ch, bool reliable,
                                                  uint32_t owner_pid) {
  if (ch == nullptr) {
    return kerr_t<ChannelUser*>(KError::Inval);
  }
  MutexGuard g(lock_);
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
  u.owner_pid = owner_pid;
  u.trigger = *trigger;
  u.poll = u.trigger;
  ch->pubs.push_back(std::move(u));
  if (reliable) {
    ch->reliable = true;
  }
  return &ch->pubs.back();
}

KResult<ChannelUser*> ChannelTable::add_subscriber(Channel* ch, bool reliable,
                                                   uint32_t owner_pid) {
  if (ch == nullptr) {
    return kerr_t<ChannelUser*>(KError::Inval);
  }
  MutexGuard g(lock_);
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
  u.owner_pid = owner_pid;
  u.trigger = *trigger;
  u.poll = u.trigger;
  ch->subs.push_back(std::move(u));
  set_active_sub_bit(ch, id, true);
  return &ch->subs.back();
}

void ChannelTable::maybe_reap_channel(Channel* ch) {
  if (ch == nullptr || !ch->pubs.empty() || !ch->subs.empty()) {
    return;
  }
  char name[96];
  if (ch->ccb.file) {
    std::snprintf(name, sizeof(name), "subspace.%llx.%d.ccb",
                  static_cast<unsigned long long>(session_id_), ch->channel_id);
    ch->ccb = {};
    unlink_shm(name);
  }
  if (ch->bcb.file) {
    std::snprintf(name, sizeof(name), "subspace.%llx.%d.bcb",
                  static_cast<unsigned long long>(session_id_), ch->channel_id);
    ch->bcb = {};
    unlink_shm(name);
  }
  if (ch->buffer.file) {
    std::snprintf(name, sizeof(name), "subspace.%llx.%d.buf0",
                  static_cast<unsigned long long>(session_id_), ch->channel_id);
    ch->buffer = {};
    unlink_shm(name);
  }
  for (size_t i = 0; i < channels_.size(); i++) {
    if (channels_[i].get() == ch) {
      channels_.erase(channels_.begin() + static_cast<std::ptrdiff_t>(i));
      break;
    }
  }
}

KStatus ChannelTable::remove_publisher(const std::string& name,
                                       int publisher_id) {
  MutexGuard g(lock_);
  Channel* ch = find(name);
  if (ch == nullptr) {
    return kerr(KError::NotFound);
  }
  for (size_t i = 0; i < ch->pubs.size(); i++) {
    if (ch->pubs[i].id == publisher_id) {
      ch->pubs.erase(ch->pubs.begin() + static_cast<std::ptrdiff_t>(i));
      maybe_reap_channel(ch);
      return kok();
    }
  }
  return kerr(KError::NotFound);
}

KStatus ChannelTable::remove_subscriber(const std::string& name,
                                        int subscriber_id) {
  MutexGuard g(lock_);
  Channel* ch = find(name);
  if (ch == nullptr) {
    return kerr(KError::NotFound);
  }
  for (size_t i = 0; i < ch->subs.size(); i++) {
    if (ch->subs[i].id == subscriber_id) {
      set_active_sub_bit(ch, subscriber_id, false);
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
        ch.pubs.erase(ch.pubs.begin() + static_cast<std::ptrdiff_t>(i));
      } else {
        i++;
      }
    }
    for (size_t i = 0; i < ch.subs.size();) {
      if (ch.subs[i].owner_pid == pid) {
        set_active_sub_bit(&ch, ch.subs[i].id, false);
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
    st.total_bytes = ch.total_bytes;
    st.total_messages = ch.total_messages;
    st.total_drops = ch.total_drops;
    st.max_message_size = ch.max_message_size;
    st.num_pubs = static_cast<int32_t>(ch.pubs.size());
    st.num_subs = static_cast<int32_t>(ch.subs.size());
    out->push_back(std::move(st));
  }
}

KResult<Publisher> ChannelTable::create_publisher(const std::string& name,
                                                  int num_slots,
                                                  int64_t slot_size,
                                                  bool reliable) {
  /* Inline find_or_create + add_publisher under one lock (Mutex is
   * non-recursive). */
  MutexGuard g(lock_);
  if (!scb_ready_) {
    return kerr_t<Publisher>(KError::Inval);
  }
  if (num_slots < 1 || slot_size < 0) {
    return kerr_t<Publisher>(KError::Inval);
  }
  Channel* ch = find(name);
  if (ch == nullptr) {
    if (static_cast<int>(channels_.size()) >= kDaveOsMaxChannels) {
      return kerr_t<Publisher>(KError::Nomem);
    }
    auto owned = std::make_unique<Channel>();
    owned->name = name;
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
  ChannelControlBlock* ccb = ccb_base(ch);
  if (ccb == nullptr) {
    return kerr_t<Publisher>(KError::Inval);
  }
  Publisher pub;
  pub.channel_ = ch;
  pub.table_ = this;
  pub.publisher_id_ = id;
  pub.reliable_ = reliable;
  pub.ccb_ = ccb;
  return pub;
}

KResult<Subscriber> ChannelTable::create_subscriber(const std::string& name,
                                                    bool reliable) {
  MutexGuard g(lock_);
  if (!scb_ready_) {
    return kerr_t<Subscriber>(KError::Inval);
  }
  Channel* ch = find(name);
  if (ch == nullptr) {
    if (static_cast<int>(channels_.size()) >= kDaveOsMaxChannels) {
      return kerr_t<Subscriber>(KError::Nomem);
    }
    auto owned = std::make_unique<Channel>();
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
  set_active_sub_bit(ch, id, true);

  ChannelControlBlock* ccb = ccb_base(ch);
  if (ch->num_slots > 0 && ccb == nullptr) {
    return kerr_t<Subscriber>(KError::Inval);
  }
  Subscriber sub;
  sub.channel_ = ch;
  sub.table_ = this;
  sub.subscriber_id_ = id;
  sub.reliable_ = reliable;
  sub.ccb_ = ccb;
  return sub;
}

}  // namespace subspace
