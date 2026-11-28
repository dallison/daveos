#include "subspace/channel.h"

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

KResult<ChannelUser*> ChannelTable::add_publisher(Channel* ch, bool reliable) {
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
  u.trigger = *trigger;
  u.poll = *poll;
  ch->pubs.push_back(std::move(u));
  return &ch->pubs.back();
}

KResult<ChannelUser*> ChannelTable::add_subscriber(Channel* ch, bool reliable) {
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
  u.trigger = *trigger;
  u.poll = *poll;
  ch->subs.push_back(std::move(u));
  return &ch->subs.back();
}

}  // namespace subspace
