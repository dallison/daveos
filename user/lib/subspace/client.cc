/*
 * Subspace userland client: ROS-wire Request/Response over syscalls.
 * Shares kernel/subspace message + serdes headers via -Ikernel.
 */

#include "subspace.h"

#include "kresult.h"
#include "subspace/messages.h"
#include "subspace/shm_layout.h"

#include <davecc_daveos_syscalls.h>
#include <syscall.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

constexpr size_t kWireMax = 16384;
constexpr size_t kMaxFds = SUBSPACE_MAX_FDS;

void set_err(char* dst, const char* msg) {
  if (dst == nullptr) {
    return;
  }
  if (msg == nullptr) {
    dst[0] = '\0';
    return;
  }
  std::strncpy(dst, msg, SUBSPACE_MAX_ERROR - 1);
  dst[SUBSPACE_MAX_ERROR - 1] = '\0';
}

void set_err_str(char* dst, const std::string& s) {
  set_err(dst, s.empty() ? "unknown error" : s.c_str());
}

long sys_subspace_open(void* resp, size_t resp_cap, int* fds, size_t fds_cap) {
  return syscall(DAVEOS_SYS_SUBSPACE_OPEN, resp, (long)resp_cap, fds,
                 (long)fds_cap);
}

long sys_subspace_call(const void* req, size_t req_len, void* resp,
                       size_t resp_cap, int* fds, size_t fds_cap) {
  return syscall(DAVEOS_SYS_SUBSPACE_CALL, req, (long)req_len, resp,
                 (long)resp_cap, fds, (long)fds_cap);
}

long sys_subspace_close(int64_t session_id) {
  return syscall(DAVEOS_SYS_SUBSPACE_CLOSE, (long)session_id);
}

bool decode_response(const uint8_t* wire, size_t cap, subspace::Response* out) {
  subspace::ros::Reader r(wire, cap);
  return static_cast<bool>(subspace::deserialize(r, out));
}

int fd_at(const int* fds, size_t n, int32_t index) {
  if (index < 0 || static_cast<size_t>(index) >= n) {
    return -1;
  }
  return fds[index];
}

bool call_rpc(const subspace::Request& req, subspace::Response* resp, int* fds,
              size_t fds_cap, long* nfd_out, char* err) {
  uint8_t req_wire[kWireMax];
  subspace::ros::Writer w(req_wire, sizeof(req_wire));
  if (!subspace::serialize(w, req)) {
    set_err(err, "serialize failed");
    return false;
  }
  uint8_t resp_wire[kWireMax];
  std::memset(resp_wire, 0, sizeof(resp_wire));
  for (size_t i = 0; i < fds_cap; i++) {
    fds[i] = -1;
  }
  long nfd = sys_subspace_call(req_wire, w.size(), resp_wire, sizeof(resp_wire),
                               fds, fds_cap);
  if (nfd < 0) {
    set_err(err, "SUBSPACE_CALL failed");
    return false;
  }
  if (!decode_response(resp_wire, sizeof(resp_wire), resp)) {
    set_err(err, "deserialize response failed");
    return false;
  }
  *nfd_out = nfd;
  return true;
}

}  // namespace

extern "C" bool subspace_client_init(SubspaceClient* client, const char* name) {
  if (client == nullptr) {
    return false;
  }
  std::memset(client, 0, sizeof(*client));
  client->scb_fd = -1;
  (void)name;

  uint8_t resp_wire[kWireMax];
  std::memset(resp_wire, 0, sizeof(resp_wire));
  int fds[kMaxFds];
  for (size_t i = 0; i < kMaxFds; i++) {
    fds[i] = -1;
  }

  long sid = sys_subspace_open(resp_wire, sizeof(resp_wire), fds, kMaxFds);
  if (sid < 0) {
    set_err(client->error, "SUBSPACE_OPEN failed");
    return false;
  }

  subspace::Response resp;
  if (!decode_response(resp_wire, sizeof(resp_wire), &resp) ||
      resp.which != subspace::ResponseKind::Init) {
    /* OPEN still returned a session; keep the id even if decode fails. */
    client->session_id = sid;
    client->scb_fd = fds[0];
    set_err(client->error, "bad Init response");
    return client->scb_fd >= 0;
  }
  if (!resp.init.error.empty()) {
    set_err_str(client->error, resp.init.error);
    client->session_id = sid;
    return false;
  }
  client->session_id = resp.init.session_id != 0 ? resp.init.session_id : sid;
  client->scb_fd =
      fd_at(fds, kMaxFds, resp.init.scb_fd_index);
  if (client->scb_fd < 0 && fds[0] >= 0) {
    client->scb_fd = fds[0];
  }
  set_err(client->error, "");
  return client->scb_fd >= 0;
}

extern "C" bool subspace_client_close(SubspaceClient* client) {
  if (client == nullptr) {
    return false;
  }
  (void)sys_subspace_close(client->session_id);
  client->session_id = 0;
  client->scb_fd = -1;
  return true;
}

extern "C" bool subspace_create_publisher(SubspaceClient* client,
                                          const char* channel, int num_slots,
                                          int64_t slot_size, bool reliable,
                                          SubspacePublisher* out) {
  if (client == nullptr || channel == nullptr || out == nullptr) {
    return false;
  }
  std::memset(out, 0, sizeof(*out));
  out->ccb_fd = out->bcb_fd = out->buffer_fd = out->poll_fd = out->trigger_fd =
      -1;
  out->num_sub_triggers = 0;
  out->ccb = nullptr;
  out->buffer = nullptr;
  out->ccb_size = 0;
  out->buffer_size = 0;

  subspace::Request req;
  req.which = subspace::RequestKind::CreatePublisher;
  req.create_publisher.channel_name = channel;
  req.create_publisher.num_slots = num_slots;
  req.create_publisher.slot_size = slot_size;
  req.create_publisher.is_local = true;
  req.create_publisher.is_reliable = reliable;

  subspace::Response resp;
  int fds[kMaxFds];
  long nfd = 0;
  if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, out->error)) {
    return false;
  }
  if (resp.which != subspace::ResponseKind::CreatePublisher) {
    set_err(out->error, "unexpected response kind");
    return false;
  }
  const auto& r = resp.create_publisher;
  if (!r.error.empty()) {
    set_err_str(out->error, r.error);
    return false;
  }

  out->channel_id = r.channel_id;
  out->publisher_id = r.publisher_id;
  out->num_slots = r.num_slots;
  out->slot_size = slot_size;
  out->reliable = reliable;
  out->ccb_fd = fd_at(fds, static_cast<size_t>(nfd), r.ccb_fd_index);
  out->bcb_fd = fd_at(fds, static_cast<size_t>(nfd), r.bcb_fd_index);
  out->poll_fd = fd_at(fds, static_cast<size_t>(nfd), r.pub_poll_fd_index);
  out->trigger_fd =
      fd_at(fds, static_cast<size_t>(nfd), r.pub_trigger_fd_index);
  out->num_sub_triggers = 0;
  for (int32_t idx : r.sub_trigger_fd_indexes) {
    if (out->num_sub_triggers >= SUBSPACE_MAX_FDS) {
      break;
    }
    int fd = fd_at(fds, static_cast<size_t>(nfd), idx);
    if (fd >= 0) {
      out->sub_trigger_fds[out->num_sub_triggers++] = fd;
    }
  }
  if (nfd > 0) {
    out->buffer_fd = fds[nfd - 1];
  }
  set_err(out->error, "");
  return out->ccb_fd >= 0 && out->buffer_fd >= 0;
}

extern "C" bool subspace_create_subscriber(SubspaceClient* client,
                                           const char* channel, bool reliable,
                                           SubspaceSubscriber* out) {
  if (client == nullptr || channel == nullptr || out == nullptr) {
    return false;
  }
  std::memset(out, 0, sizeof(*out));
  out->ccb_fd = out->bcb_fd = out->buffer_fd = out->poll_fd = out->trigger_fd =
      -1;
  out->ccb = nullptr;
  out->buffer = nullptr;
  out->ccb_size = 0;
  out->buffer_size = 0;

  subspace::Request req;
  req.which = subspace::RequestKind::CreateSubscriber;
  req.create_subscriber.channel_name = channel;
  req.create_subscriber.is_reliable = reliable;
  req.create_subscriber.is_local = true;

  subspace::Response resp;
  int fds[kMaxFds];
  long nfd = 0;
  if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, out->error)) {
    return false;
  }
  if (resp.which != subspace::ResponseKind::CreateSubscriber) {
    set_err(out->error, "unexpected response kind");
    return false;
  }
  const auto& r = resp.create_subscriber;
  if (!r.error.empty()) {
    set_err_str(out->error, r.error);
    return false;
  }

  out->channel_id = r.channel_id;
  out->subscriber_id = r.subscriber_id;
  out->num_slots = r.num_slots;
  out->slot_size = r.slot_size;
  out->reliable = reliable;
  out->ccb_fd = fd_at(fds, static_cast<size_t>(nfd), r.ccb_fd_index);
  out->bcb_fd = fd_at(fds, static_cast<size_t>(nfd), r.bcb_fd_index);
  out->trigger_fd = fd_at(fds, static_cast<size_t>(nfd), r.trigger_fd_index);
  out->poll_fd = fd_at(fds, static_cast<size_t>(nfd), r.poll_fd_index);
  out->num_pub_triggers = 0;
  for (int32_t idx : r.reliable_pub_trigger_fd_indexes) {
    if (out->num_pub_triggers >= SUBSPACE_MAX_FDS) {
      break;
    }
    int fd = fd_at(fds, static_cast<size_t>(nfd), idx);
    if (fd >= 0) {
      out->pub_trigger_fds[out->num_pub_triggers++] = fd;
    }
  }
  if (nfd > 0 && out->ccb_fd >= 0) {
    out->buffer_fd = fds[nfd - 1];
    if (out->buffer_fd == out->poll_fd || out->buffer_fd == out->trigger_fd ||
        out->buffer_fd == out->ccb_fd || out->buffer_fd == out->bcb_fd) {
      out->buffer_fd = -1;
    }
  }
  set_err(out->error, "");
  return true;
}

extern "C" bool subspace_remove_publisher(SubspaceClient* client,
                                          const char* channel, int publisher_id,
                                          char* error_out) {
  if (client == nullptr || channel == nullptr) {
    return false;
  }
  subspace::Request req;
  req.which = subspace::RequestKind::RemovePublisher;
  req.remove_publisher.channel_name = channel;
  req.remove_publisher.publisher_id = publisher_id;
  subspace::Response resp;
  int fds[kMaxFds];
  long nfd = 0;
  char err[SUBSPACE_MAX_ERROR]{};
  if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, err)) {
    set_err(error_out, err);
    return false;
  }
  if (resp.which != subspace::ResponseKind::RemovePublisher) {
    set_err(error_out, "unexpected response kind");
    return false;
  }
  if (!resp.remove_publisher.error.empty()) {
    set_err_str(error_out, resp.remove_publisher.error);
    return false;
  }
  set_err(error_out, "");
  return true;
}

extern "C" bool subspace_remove_subscriber(SubspaceClient* client,
                                           const char* channel,
                                           int subscriber_id, char* error_out) {
  if (client == nullptr || channel == nullptr) {
    return false;
  }
  subspace::Request req;
  req.which = subspace::RequestKind::RemoveSubscriber;
  req.remove_subscriber.channel_name = channel;
  req.remove_subscriber.subscriber_id = subscriber_id;
  subspace::Response resp;
  int fds[kMaxFds];
  long nfd = 0;
  char err[SUBSPACE_MAX_ERROR]{};
  if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, err)) {
    set_err(error_out, err);
    return false;
  }
  if (resp.which != subspace::ResponseKind::RemoveSubscriber) {
    set_err(error_out, "unexpected response kind");
    return false;
  }
  if (!resp.remove_subscriber.error.empty()) {
    set_err_str(error_out, resp.remove_subscriber.error);
    return false;
  }
  set_err(error_out, "");
  return true;
}

extern "C" bool subspace_channel_info(SubspaceClient* client, const char* channel,
                                      int* num_pubs, int* num_subs,
                                      char* error_out) {
  if (client == nullptr || channel == nullptr) {
    return false;
  }
  subspace::Request req;
  req.which = subspace::RequestKind::GetChannelInfo;
  req.get_channel_info.channel_name = channel;
  subspace::Response resp;
  int fds[kMaxFds];
  long nfd = 0;
  char err[SUBSPACE_MAX_ERROR]{};
  if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, err)) {
    set_err(error_out, err);
    return false;
  }
  if (resp.which != subspace::ResponseKind::GetChannelInfo) {
    set_err(error_out, "unexpected response kind");
    return false;
  }
  if (!resp.get_channel_info.error.empty()) {
    set_err_str(error_out, resp.get_channel_info.error);
    return false;
  }
  if (resp.get_channel_info.channels.empty()) {
    set_err(error_out, "no such channel");
    return false;
  }
  const auto& info = resp.get_channel_info.channels[0];
  if (num_pubs != nullptr) {
    *num_pubs = info.num_pubs;
  }
  if (num_subs != nullptr) {
    *num_subs = info.num_subs;
  }
  set_err(error_out, "");
  return true;
}

extern "C" bool subspace_get_triggers(SubspaceClient* client, const char* channel,
                                      SubspacePublisher* pub, char* error_out) {
  if (client == nullptr || channel == nullptr || pub == nullptr) {
    return false;
  }
  subspace::Request req;
  req.which = subspace::RequestKind::GetTriggers;
  req.get_triggers.channel_name = channel;
  subspace::Response resp;
  int fds[kMaxFds];
  long nfd = 0;
  char err[SUBSPACE_MAX_ERROR]{};
  if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, err)) {
    set_err(error_out, err);
    return false;
  }
  if (resp.which != subspace::ResponseKind::GetTriggers) {
    set_err(error_out, "unexpected response kind");
    return false;
  }
  if (!resp.get_triggers.error.empty()) {
    set_err_str(error_out, resp.get_triggers.error);
    return false;
  }
  pub->num_sub_triggers = 0;
  for (int32_t idx : resp.get_triggers.sub_trigger_fd_indexes) {
    if (pub->num_sub_triggers >= SUBSPACE_MAX_FDS) {
      break;
    }
    int fd = fd_at(fds, static_cast<size_t>(nfd), idx);
    if (fd >= 0) {
      pub->sub_trigger_fds[pub->num_sub_triggers++] = fd;
    }
  }
  set_err(error_out, "");
  set_err(pub->error, "");
  return true;
}

namespace {

bool map_fd(int fd, void** addr, size_t* size_out, char* err) {
  if (fd < 0 || addr == nullptr || size_out == nullptr) {
    set_err(err, "bad map args");
    return false;
  }
  struct stat st {};
  if (fstat(fd, &st) != 0 || st.st_size <= 0) {
    set_err(err, "fstat shm failed");
    return false;
  }
  size_t sz = static_cast<size_t>(st.st_size);
  void* p = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED) {
    set_err(err, "mmap failed");
    return false;
  }
  *addr = p;
  *size_out = sz;
  return true;
}

void wake_subscribers(SubspacePublisher* pub) {
  uint64_t one = 1;
  for (int i = 0; i < pub->num_sub_triggers; i++) {
    int fd = pub->sub_trigger_fds[i];
    if (fd >= 0) {
      (void)write(fd, &one, sizeof(one));
    }
  }
}

}  // namespace

extern "C" bool subspace_publisher_map(SubspacePublisher* pub) {
  if (pub == nullptr) {
    return false;
  }
  if (pub->ccb != nullptr && pub->buffer != nullptr) {
    return true;
  }
  if (!map_fd(pub->ccb_fd, &pub->ccb, &pub->ccb_size, pub->error)) {
    return false;
  }
  if (!map_fd(pub->buffer_fd, &pub->buffer, &pub->buffer_size, pub->error)) {
    return false;
  }
  auto* ccb = static_cast<subspace::ChannelControlBlock*>(pub->ccb);
  if (ccb->version != subspace::kDaveOsCcbVersion) {
    set_err(pub->error, "unexpected CCB version");
    return false;
  }
  if (pub->num_slots <= 0) {
    pub->num_slots = ccb->num_slots;
  }
  if (pub->slot_size <= 0) {
    pub->slot_size = ccb->slot_size;
  }
  set_err(pub->error, "");
  return true;
}

extern "C" bool subspace_subscriber_map(SubspaceSubscriber* sub) {
  if (sub == nullptr) {
    return false;
  }
  if (sub->ccb != nullptr && sub->buffer != nullptr) {
    return true;
  }
  if (sub->ccb_fd < 0 || sub->buffer_fd < 0) {
    set_err(sub->error, "no channel memory yet");
    return false;
  }
  if (!map_fd(sub->ccb_fd, &sub->ccb, &sub->ccb_size, sub->error)) {
    return false;
  }
  if (!map_fd(sub->buffer_fd, &sub->buffer, &sub->buffer_size, sub->error)) {
    return false;
  }
  auto* ccb = static_cast<subspace::ChannelControlBlock*>(sub->ccb);
  if (ccb->version != subspace::kDaveOsCcbVersion) {
    set_err(sub->error, "unexpected CCB version");
    return false;
  }
  if (sub->num_slots <= 0) {
    sub->num_slots = ccb->num_slots;
  }
  if (sub->slot_size <= 0) {
    sub->slot_size = ccb->slot_size;
  }
  set_err(sub->error, "");
  return true;
}

extern "C" uint64_t subspace_publish(SubspacePublisher* pub, const void* data,
                                     size_t len) {
  if (pub == nullptr || data == nullptr) {
    return 0;
  }
  if (!subspace_publisher_map(pub)) {
    return 0;
  }
  auto* ccb = static_cast<subspace::ChannelControlBlock*>(pub->ccb);
  if (len > static_cast<size_t>(ccb->slot_size)) {
    set_err(pub->error, "message too large");
    return 0;
  }
  const int num_slots = ccb->num_slots;
  uint64_t* free_bits = subspace::CcbFreeWords(ccb);
  int slot_id = -1;
  for (;;) {
    for (int attempt = 0; attempt < num_slots; attempt++) {
      int cand =
          subspace::BitSetFindFirst(free_bits, static_cast<size_t>(num_slots));
      if (cand < 0) {
        break;
      }
      if (subspace::BitSetClearWasSet(free_bits, static_cast<size_t>(cand))) {
        slot_id = cand;
        break;
      }
    }
    if (slot_id >= 0) {
      break;
    }
    if (!pub->reliable) {
      set_err(pub->error, "no free slots");
      return 0;
    }
    if (pub->poll_fd < 0) {
      set_err(pub->error, "reliable publish: no poll fd");
      return 0;
    }
    uint64_t junk = 0;
    if (read(pub->poll_fd, &junk, sizeof(junk)) < 0) {
      set_err(pub->error, "reliable publish wait failed");
      return 0;
    }
  }

  subspace::MessageSlot* slots = subspace::CcbSlots(ccb);
  subspace::MessageSlot* slot = &slots[slot_id];
  const size_t stride = subspace::SlotStride(ccb->slot_size);
  auto* prefix = reinterpret_cast<subspace::MessagePrefix*>(
      static_cast<char*>(pub->buffer) + stride * static_cast<size_t>(slot_id));
  void* payload = reinterpret_cast<char*>(prefix) + subspace::kMessagePrefixSize;
  std::memcpy(payload, data, len);

  uint64_t ordinal =
      ccb->next_ordinal.fetch_add(1, std::memory_order_relaxed);
  slot->ordinal.store(ordinal, std::memory_order_relaxed);
  slot->message_size.store(len, std::memory_order_relaxed);

  uint64_t active =
      ccb->active_subscribers.load(std::memory_order_acquire);
  int pending = 0;
  for (int s = 0; s < subspace::kDaveOsMaxSlotOwners; s++) {
    if ((active >> s) & 1) {
      pending++;
      subspace::BitSetSet(subspace::CcbAvailableWords(ccb, s),
                          static_cast<size_t>(slot_id));
    }
  }

  std::memset(prefix, 0, sizeof(*prefix));
  prefix->slot_id = slot_id;
  prefix->message_size = len;
  prefix->ordinal = ordinal;
  prefix->vchan_id = -1;

  ccb->total_messages.fetch_add(1, std::memory_order_relaxed);
  ccb->total_bytes.fetch_add(len, std::memory_order_relaxed);

  if (pending == 0) {
    /* No subscribers: retire immediately. */
    slot->refs.store(0, std::memory_order_release);
    subspace::BitSetSet(free_bits, static_cast<size_t>(slot_id));
  } else {
    slot->refs.store(static_cast<uint64_t>(pending), std::memory_order_release);
    wake_subscribers(pub);
  }
  set_err(pub->error, "");
  return ordinal;
}

extern "C" size_t subspace_read(SubspaceSubscriber* sub, void* out, size_t cap,
                                bool wait) {
  if (sub == nullptr || out == nullptr) {
    return 0;
  }
  if (!subspace_subscriber_map(sub)) {
    return 0;
  }
  auto* ccb = static_cast<subspace::ChannelControlBlock*>(sub->ccb);
  const int sub_id = sub->subscriber_id;
  if (sub_id < 0 || sub_id >= subspace::kDaveOsMaxSlotOwners) {
    set_err(sub->error, "bad subscriber id");
    return 0;
  }
  uint64_t* avail = subspace::CcbAvailableWords(ccb, sub_id);
  const int num_slots = ccb->num_slots;

  for (;;) {
    int slot_id =
        subspace::BitSetFindFirst(avail, static_cast<size_t>(num_slots));
    if (slot_id >= 0 &&
        subspace::BitSetClearWasSet(avail, static_cast<size_t>(slot_id))) {
      subspace::MessageSlot* slots = subspace::CcbSlots(ccb);
      subspace::MessageSlot* slot = &slots[slot_id];
      size_t len = static_cast<size_t>(
          slot->message_size.load(std::memory_order_acquire));
      const size_t stride = subspace::SlotStride(ccb->slot_size);
      const char* payload =
          static_cast<char*>(sub->buffer) +
          stride * static_cast<size_t>(slot_id) + subspace::kMessagePrefixSize;
      size_t copy = len;
      if (copy > cap) {
        copy = cap;
      }
      std::memcpy(out, payload, copy);

      uint64_t left =
          slot->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
      if (left == 0) {
        subspace::BitSetSet(subspace::CcbFreeWords(ccb),
                            static_cast<size_t>(slot_id));
        /* Wake reliable publishers waiting for a free slot. */
        uint64_t one = 1;
        for (int i = 0; i < sub->num_pub_triggers; i++) {
          int fd = sub->pub_trigger_fds[i];
          if (fd >= 0) {
            (void)write(fd, &one, sizeof(one));
          }
        }
      }
      /* Do not drain poll_fd here: a blocking read hangs when the counter
       * is already zero (extra wakeups are harmless in the wait loop). */
      set_err(sub->error, "");
      return len;
    }
    if (!wait) {
      set_err(sub->error, "no message");
      return 0;
    }
    if (sub->poll_fd < 0) {
      set_err(sub->error, "no poll fd");
      return 0;
    }
    uint64_t junk = 0;
    if (read(sub->poll_fd, &junk, sizeof(junk)) < 0) {
      set_err(sub->error, "poll read failed");
      return 0;
    }
  }
}
