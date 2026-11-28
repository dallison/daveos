#include "subspace/channel.h"

#include "vfs.h"

#include <cstdio>
#include <cstring>

namespace subspace {

namespace {

void write_ccb_header(Vnode* vn, const char* name, int num_slots) {
  /* Offsets match ChannelControlBlock: name[64], num_slots, ..., version@72. */
  char namebuf[kMaxChannelName]{};
  size_t n = std::strlen(name);
  if (n >= kMaxChannelName) {
    n = kMaxChannelName - 1;
  }
  std::memcpy(namebuf, name, n);
  (void)shm_kwrite(vn, 0, namebuf, kMaxChannelName);
  int32_t slots = num_slots;
  (void)shm_kwrite(vn, 64, &slots, sizeof(slots));
  int32_t queue_size = 0;
  (void)shm_kwrite(vn, 68, &queue_size, sizeof(queue_size));
  uint32_t version = kCcbVersion;
  (void)shm_kwrite(vn, 72, &version, sizeof(version));
}

void unlink_shm(const char* path_suffix) {
  char path[VFS_NAME_MAX];
  std::snprintf(path, sizeof(path), "/dev/shm/%s", path_suffix);
  (void)vfs.unlink(path, nullptr);
}

}  // namespace

KStatus ChannelTable::init_scb() {
  MutexGuard g(lock_);
  if (scb_ready_) {
    return kok();
  }
  char name[64];
  std::snprintf(name, sizeof(name), "subspace.%llx.scb",
                static_cast<unsigned long long>(session_id_));
  auto scb = shm_create(name, kScbSize);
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
  std::snprintf(name, sizeof(name), "subspace.%llx.%d.ccb",
                static_cast<unsigned long long>(session_id_), ch->channel_id);
  auto ccb = shm_create(name, ccb_size_bytes(ch->num_slots));
  if (!ccb) {
    return kerr(ccb.error());
  }
  write_ccb_header(ccb->vnode.get(), ch->name.c_str(), ch->num_slots);
  ch->ccb = *ccb;

  std::snprintf(name, sizeof(name), "subspace.%llx.%d.bcb",
                static_cast<unsigned long long>(session_id_), ch->channel_id);
  auto bcb = shm_create(name, bcb_size_bytes());
  if (!bcb) {
    return kerr(bcb.error());
  }
  ch->bcb = *bcb;

  std::snprintf(name, sizeof(name), "subspace.%llx.%d.buf0",
                static_cast<unsigned long long>(session_id_), ch->channel_id);
  auto buf =
      shm_create(name, buffer_size_bytes(ch->slot_size, ch->num_slots));
  if (!buf) {
    return kerr(buf.error());
  }
  ch->buffer = *buf;

  /* Record buffer 0 size in BCB sizes[0] (after refs[] array). */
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
    if (ch.name == name) {
      return &ch;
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

  Channel ch;
  ch.name = name;
  ch.channel_id = next_channel_id_++;
  ch.num_slots = num_slots;
  ch.slot_size = slot_size;
  ch.reliable = reliable;
  ch.type = type;
  if (num_slots > 0) {
    if (auto st = allocate_channel_memory(&ch); !st) {
      return kerr_t<Channel*>(st.error());
    }
  }
  channels_.push_back(std::move(ch));
  return &channels_.back();
}

KResult<ChannelUser*> ChannelTable::add_publisher(Channel* ch, bool reliable,
                                                  uint32_t owner_pid) {
  if (ch == nullptr) {
    return kerr_t<ChannelUser*>(KError::Inval);
  }
  MutexGuard g(lock_);
  if (static_cast<int>(ch->pubs.size()) >= kDaveOsMaxSlotOwners) {
    return kerr_t<ChannelUser*>(KError::Nomem);
  }
  auto trigger = make_eventfd();
  if (!trigger) {
    return kerr_t<ChannelUser*>(trigger.error());
  }
  auto poll = make_eventfd();
  if (!poll) {
    return kerr_t<ChannelUser*>(poll.error());
  }
  ChannelUser u;
  u.id = next_pub_id_++;
  u.is_publisher = true;
  u.reliable = reliable;
  u.owner_pid = owner_pid;
  u.trigger = *trigger;
  u.poll = *poll;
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
  if (static_cast<int>(ch->subs.size()) >= kDaveOsMaxSlotOwners) {
    return kerr_t<ChannelUser*>(KError::Nomem);
  }
  auto trigger = make_eventfd();
  if (!trigger) {
    return kerr_t<ChannelUser*>(trigger.error());
  }
  auto poll = make_eventfd();
  if (!poll) {
    return kerr_t<ChannelUser*>(poll.error());
  }
  ChannelUser u;
  u.id = next_sub_id_++;
  u.is_publisher = false;
  u.reliable = reliable;
  u.owner_pid = owner_pid;
  u.trigger = *trigger;
  u.poll = *poll;
  ch->subs.push_back(std::move(u));
  return &ch->subs.back();
}

void ChannelTable::maybe_reap_channel(Channel* ch) {
  if (ch == nullptr || !ch->pubs.empty() || !ch->subs.empty()) {
    return;
  }
  /* Drop SHM objects when the last user leaves. */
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
    if (&channels_[i] == ch) {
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
    Channel& ch = channels_[ci];
    for (size_t i = 0; i < ch.pubs.size();) {
      if (ch.pubs[i].owner_pid == pid) {
        ch.pubs.erase(ch.pubs.begin() + static_cast<std::ptrdiff_t>(i));
      } else {
        i++;
      }
    }
    for (size_t i = 0; i < ch.subs.size();) {
      if (ch.subs[i].owner_pid == pid) {
        ch.subs.erase(ch.subs.begin() + static_cast<std::ptrdiff_t>(i));
      } else {
        i++;
      }
    }
    if (ch.pubs.empty() && ch.subs.empty()) {
      maybe_reap_channel(&ch);
      /* maybe_reap erased; restart scan from same index. */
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
  for (auto& ch : channels_) {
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
  for (auto& ch : channels_) {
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

}  // namespace subspace
