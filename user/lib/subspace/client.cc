/*
 * Subspace userland client: ROS-wire Request/Response over syscalls.
 * Shares kernel/subspace message + serdes headers via -Ikernel.
 */

#include "subspace.h"

#include "kresult.h"
#include "subspace/channel_ops.h"
#include "subspace/crc32.h"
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

extern "C" void subspace_set_crc32(SubspaceCrc32Fn fn) {
  subspace::crc32_set(fn);
}

extern "C" bool subspace_create_publisher(SubspaceClient* client,
                                          const char* channel, int num_slots,
                                          int64_t slot_size, bool reliable,
                                          SubspacePublisher* out) {
  SubspacePublisherOptions opts{};
  opts.num_slots = num_slots;
  opts.slot_size = slot_size;
  opts.reliable = reliable;
  return subspace_create_publisher_opts(client, channel, &opts, out);
}

extern "C" bool subspace_create_publisher_opts(
    SubspaceClient* client, const char* channel,
    const SubspacePublisherOptions* opts, SubspacePublisher* out) {
  if (client == nullptr || channel == nullptr || opts == nullptr ||
      out == nullptr) {
    return false;
  }
  std::memset(out, 0, sizeof(*out));
  out->ccb_fd = out->bcb_fd = out->buffer_fd = out->poll_fd = out->trigger_fd =
      out->retirement_fd = -1;
  out->num_sub_triggers = 0;
  out->num_retirement_fds = 0;
  out->num_buffers = 0;
  out->ccb = nullptr;
  out->buffer = nullptr;
  out->ccb_size = 0;
  out->buffer_size = 0;
  for (int i = 0; i < SUBSPACE_MAX_BUFFERS; i++) {
    out->buffer_fds[i] = -1;
    out->buffers[i] = nullptr;
    out->buffer_sizes[i] = 0;
    out->buffer_slot_sizes[i] = 0;
  }
  for (int i = 0; i < SUBSPACE_MAX_FDS; i++) {
    out->retirement_fds[i] = -1;
  }
  std::strncpy(out->channel_name, channel, sizeof(out->channel_name) - 1);

  subspace::Request req;
  req.which = subspace::RequestKind::CreatePublisher;
  req.create_publisher.channel_name = channel;
  req.create_publisher.num_slots = opts->num_slots;
  req.create_publisher.slot_size = opts->slot_size;
  req.create_publisher.is_local = true;
  req.create_publisher.is_reliable = opts->reliable;
  req.create_publisher.is_fixed_size = opts->fixed_size;
  req.create_publisher.checksum_size = opts->checksum_size;
  req.create_publisher.max_slot_size = opts->max_slot_size;
  req.create_publisher.notify_retirement = opts->notify_retirement;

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
  out->slot_size = opts->slot_size;
  out->reliable = opts->reliable;
  out->fixed_size = opts->fixed_size;
  out->checksum_size = opts->checksum_size;
  out->max_slot_size = opts->max_slot_size;
  out->ccb_fd = fd_at(fds, static_cast<size_t>(nfd), r.ccb_fd_index);
  out->bcb_fd = fd_at(fds, static_cast<size_t>(nfd), r.bcb_fd_index);
  out->poll_fd = fd_at(fds, static_cast<size_t>(nfd), r.pub_poll_fd_index);
  out->trigger_fd =
      fd_at(fds, static_cast<size_t>(nfd), r.pub_trigger_fd_index);
  out->retirement_fd =
      fd_at(fds, static_cast<size_t>(nfd), r.retirement_fd_index);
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
  out->num_retirement_fds = 0;
  for (int32_t idx : r.retirement_fd_indexes) {
    if (out->num_retirement_fds >= SUBSPACE_MAX_FDS) {
      break;
    }
    int fd = fd_at(fds, static_cast<size_t>(nfd), idx);
    if (fd >= 0) {
      out->retirement_fds[out->num_retirement_fds++] = fd;
    }
  }
  if (nfd > 0) {
    out->buffer_fd = fds[nfd - 1];
    out->buffer_fds[0] = out->buffer_fd;
    out->buffer_slot_sizes[0] = opts->slot_size;
    out->num_buffers = out->buffer_fd >= 0 ? 1 : 0;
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
  out->num_buffers = 0;
  out->num_retirement_fds = 0;
  out->ccb = nullptr;
  out->buffer = nullptr;
  out->ccb_size = 0;
  out->buffer_size = 0;
  for (int i = 0; i < SUBSPACE_MAX_BUFFERS; i++) {
    out->buffer_fds[i] = -1;
    out->buffers[i] = nullptr;
    out->buffer_sizes[i] = 0;
    out->buffer_slot_sizes[i] = 0;
  }
  for (int i = 0; i < SUBSPACE_MAX_FDS; i++) {
    out->retirement_fds[i] = -1;
  }
  std::strncpy(out->channel_name, channel, sizeof(out->channel_name) - 1);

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
  out->checksum_size = r.checksum_size;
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
  out->num_retirement_fds = 0;
  for (int32_t idx : r.retirement_fd_indexes) {
    if (out->num_retirement_fds >= SUBSPACE_MAX_FDS) {
      break;
    }
    int fd = fd_at(fds, static_cast<size_t>(nfd), idx);
    if (fd >= 0) {
      out->retirement_fds[out->num_retirement_fds++] = fd;
    }
  }
  if (nfd > 0 && out->ccb_fd >= 0) {
    out->buffer_fd = fds[nfd - 1];
    if (out->buffer_fd == out->poll_fd || out->buffer_fd == out->trigger_fd ||
        out->buffer_fd == out->ccb_fd || out->buffer_fd == out->bcb_fd) {
      out->buffer_fd = -1;
    }
    if (out->buffer_fd >= 0) {
      out->buffer_fds[0] = out->buffer_fd;
      out->buffer_slot_sizes[0] = out->slot_size;
      out->num_buffers = 1;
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
  pub->num_retirement_fds = 0;
  for (int32_t idx : resp.get_triggers.retirement_fd_indexes) {
    if (pub->num_retirement_fds >= SUBSPACE_MAX_FDS) {
      break;
    }
    int fd = fd_at(fds, static_cast<size_t>(nfd), idx);
    if (fd >= 0) {
      pub->retirement_fds[pub->num_retirement_fds++] = fd;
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

void notify_retirement_fds(const int* fds, int n, int slot_id) {
  if (fds == nullptr || slot_id < 0) {
    return;
  }
  int32_t id = static_cast<int32_t>(slot_id);
  for (int i = 0; i < n; i++) {
    if (fds[i] >= 0) {
      (void)write(fds[i], &id, sizeof(id));
    }
  }
}

template <class T>
void sync_newest_buffer_alias(T* x) {
  if (x->num_buffers > 0) {
    int i = x->num_buffers - 1;
    x->buffer_fd = x->buffer_fds[i];
    x->buffer = x->buffers[i];
    x->buffer_size = x->buffer_sizes[i];
  }
}

template <class T>
bool map_all_buffers(T* x) {
  for (int i = 0; i < x->num_buffers; i++) {
    if (x->buffers[i] != nullptr) {
      continue;
    }
    if (x->buffer_fds[i] < 0) {
      set_err(x->error, "missing buffer fd");
      return false;
    }
    if (!map_fd(x->buffer_fds[i], &x->buffers[i], &x->buffer_sizes[i],
                x->error)) {
      return false;
    }
    if (x->buffer_slot_sizes[i] <= 0 && x->num_slots > 0 &&
        x->buffer_sizes[i] > 0) {
      size_t stride = x->buffer_sizes[i] / static_cast<size_t>(x->num_slots);
      if (stride > subspace::kMessagePrefixSize) {
        x->buffer_slot_sizes[i] =
            static_cast<int64_t>(stride - subspace::kMessagePrefixSize);
      }
    }
  }
  sync_newest_buffer_alias(x);
  return true;
}

bool apply_get_buffers(SubspaceClient* /*client*/, const char* channel,
                       int* buffer_fds, void** buffers, size_t* buffer_sizes,
                       int64_t* buffer_slot_sizes, int* num_buffers,
                       int64_t* slot_size, void** ccb, size_t* ccb_size,
                       int* ccb_fd, int* bcb_fd, int* buffer_fd_alias,
                       void** buffer_alias, size_t* buffer_size_alias,
                       int* num_slots, char* err) {
  subspace::Request req;
  req.which = subspace::RequestKind::GetBuffers;
  req.get_buffers.channel_name = channel;
  subspace::Response resp;
  int fds[kMaxFds];
  long nfd = 0;
  if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, err)) {
    return false;
  }
  if (resp.which != subspace::ResponseKind::GetBuffers) {
    set_err(err, "unexpected response kind");
    return false;
  }
  if (!resp.get_buffers.error.empty()) {
    set_err_str(err, resp.get_buffers.error);
    return false;
  }
  *slot_size = resp.get_buffers.slot_size;
  int n = resp.get_buffers.num_buffers;
  if (n < 0 || n > SUBSPACE_MAX_BUFFERS) {
    set_err(err, "bad buffer count");
    return false;
  }
  for (int i = 0; i < n; i++) {
    int fd = fd_at(fds, static_cast<size_t>(nfd),
                   resp.get_buffers.buffer_fd_indexes[static_cast<size_t>(i)]);
    if (fd < 0) {
      set_err(err, "bad buffer fd");
      return false;
    }
    if (i < *num_buffers && buffer_fds[i] == fd && buffers[i] != nullptr) {
      continue;
    }
    if (i < *num_buffers && buffers[i] != nullptr &&
        buffer_sizes[i] > 0) {
      (void)munmap(buffers[i], buffer_sizes[i]);
      buffers[i] = nullptr;
      buffer_sizes[i] = 0;
    }
    buffer_fds[i] = fd;
    if (!map_fd(fd, &buffers[i], &buffer_sizes[i], err)) {
      return false;
    }
    if (*num_slots > 0 && buffer_sizes[i] > 0) {
      size_t stride = buffer_sizes[i] / static_cast<size_t>(*num_slots);
      if (stride > subspace::kMessagePrefixSize) {
        buffer_slot_sizes[i] =
            static_cast<int64_t>(stride - subspace::kMessagePrefixSize);
      }
    }
  }
  *num_buffers = n;
  if (n > 0) {
    *buffer_fd_alias = buffer_fds[n - 1];
    *buffer_alias = buffers[n - 1];
    *buffer_size_alias = buffer_sizes[n - 1];
  }
  (void)ccb;
  (void)ccb_size;
  (void)ccb_fd;
  (void)bcb_fd;
  return true;
}

}  // namespace

extern "C" bool subspace_publisher_map(SubspacePublisher* pub) {
  if (pub == nullptr) {
    return false;
  }
  if (pub->ccb == nullptr) {
    if (!map_fd(pub->ccb_fd, &pub->ccb, &pub->ccb_size, pub->error)) {
      return false;
    }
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
  if (pub->num_buffers < 1 && pub->buffer_fd >= 0) {
    pub->buffer_fds[0] = pub->buffer_fd;
    pub->buffer_slot_sizes[0] = pub->slot_size;
    pub->num_buffers = 1;
  }
  if (!map_all_buffers(pub)) {
    return false;
  }
  set_err(pub->error, "");
  return true;
}

extern "C" bool subspace_subscriber_map(SubspaceSubscriber* sub) {
  if (sub == nullptr) {
    return false;
  }
  if (sub->ccb_fd < 0) {
    set_err(sub->error, "no channel memory yet");
    return false;
  }
  if (sub->ccb == nullptr) {
    if (!map_fd(sub->ccb_fd, &sub->ccb, &sub->ccb_size, sub->error)) {
      return false;
    }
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
  if (sub->num_buffers < 1 && sub->buffer_fd >= 0) {
    sub->buffer_fds[0] = sub->buffer_fd;
    sub->buffer_slot_sizes[0] = sub->slot_size;
    sub->num_buffers = 1;
  }
  if (sub->num_buffers < 1) {
    set_err(sub->error, "no channel memory yet");
    return false;
  }
  if (!map_all_buffers(sub)) {
    return false;
  }
  set_err(sub->error, "");
  return true;
}

extern "C" bool subspace_publisher_refresh_buffers(SubspaceClient* client,
                                                   SubspacePublisher* pub) {
  if (client == nullptr || pub == nullptr || pub->channel_name[0] == '\0') {
    return false;
  }
  if (!subspace_publisher_map(pub)) {
    return false;
  }
  return apply_get_buffers(
      client, pub->channel_name, pub->buffer_fds, pub->buffers, pub->buffer_sizes,
      pub->buffer_slot_sizes, &pub->num_buffers, &pub->slot_size, &pub->ccb,
      &pub->ccb_size, &pub->ccb_fd, &pub->bcb_fd, &pub->buffer_fd, &pub->buffer,
      &pub->buffer_size, &pub->num_slots, pub->error);
}

extern "C" bool subspace_subscriber_refresh_buffers(SubspaceClient* client,
                                                    SubspaceSubscriber* sub) {
  if (client == nullptr || sub == nullptr || sub->channel_name[0] == '\0') {
    return false;
  }
  if (sub->ccb == nullptr && !subspace_subscriber_map(sub)) {
    /* map may fail before buffers exist; still try get_buffers. */
  }
  if (sub->ccb == nullptr) {
    if (sub->ccb_fd < 0 ||
        !map_fd(sub->ccb_fd, &sub->ccb, &sub->ccb_size, sub->error)) {
      return false;
    }
  }
  return apply_get_buffers(
      client, sub->channel_name, sub->buffer_fds, sub->buffers, sub->buffer_sizes,
      sub->buffer_slot_sizes, &sub->num_buffers, &sub->slot_size, &sub->ccb,
      &sub->ccb_size, &sub->ccb_fd, &sub->bcb_fd, &sub->buffer_fd, &sub->buffer,
      &sub->buffer_size, &sub->num_slots, sub->error);
}

extern "C" bool subspace_resize_channel(SubspaceClient* client,
                                        const char* channel,
                                        int64_t new_slot_size,
                                        SubspacePublisher* pub,
                                        char* error_out) {
  char* err = error_out;
  if (err == nullptr && pub != nullptr) {
    err = pub->error;
  }
  if (client == nullptr || channel == nullptr) {
    set_err(err, "bad args");
    return false;
  }
  subspace::Request req;
  req.which = subspace::RequestKind::ResizeChannel;
  req.resize_channel.channel_name = channel;
  req.resize_channel.new_slot_size = new_slot_size;
  subspace::Response resp;
  int fds[kMaxFds];
  long nfd = 0;
  if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, err)) {
    return false;
  }
  if (resp.which != subspace::ResponseKind::ResizeChannel) {
    set_err(err, "unexpected response kind");
    return false;
  }
  if (!resp.resize_channel.error.empty()) {
    set_err_str(err, resp.resize_channel.error);
    return false;
  }
  if (pub != nullptr) {
    pub->slot_size = resp.resize_channel.slot_size;
    if (resp.resize_channel.new_buffer_fd_index >= 0) {
      int fd = fd_at(fds, static_cast<size_t>(nfd),
                     resp.resize_channel.new_buffer_fd_index);
      int idx = resp.resize_channel.buffer_index;
      if (fd < 0 || idx < 0 || idx >= SUBSPACE_MAX_BUFFERS) {
        set_err(err, "bad resize buffer");
        return false;
      }
      pub->buffer_fds[idx] = fd;
      pub->buffers[idx] = nullptr;
      pub->buffer_sizes[idx] = 0;
      pub->buffer_slot_sizes[idx] = resp.resize_channel.slot_size;
      if (idx + 1 > pub->num_buffers) {
        pub->num_buffers = idx + 1;
      }
      if (!map_all_buffers(pub)) {
        return false;
      }
    }
  }
  set_err(err, "");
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

  if (len > static_cast<size_t>(pub->slot_size)) {
    if (pub->fixed_size) {
      set_err(pub->error, "message too large for fixed-size channel");
      return 0;
    }
    if (pub->channel_name[0] == '\0') {
      set_err(pub->error, "cannot auto-resize without channel name");
      return 0;
    }
    int64_t want = pub->slot_size < 1 ? 1 : pub->slot_size;
    while (static_cast<size_t>(want) < len) {
      want = subspace::ExpandSlotSize(want);
    }
    if (pub->max_slot_size > 0 && want > pub->max_slot_size) {
      want = pub->max_slot_size;
    }
    if (static_cast<size_t>(want) < len) {
      set_err(pub->error, "message exceeds max_slot_size");
      return 0;
    }
    /* Resize via a temporary client session handle is not available; use
     * SUBSPACE_CALL through a stack client that only needs session from
     * the open already held by this process — pass nullptr client and
     * craft RPC here. */
    subspace::Request req;
    req.which = subspace::RequestKind::ResizeChannel;
    req.resize_channel.channel_name = pub->channel_name;
    req.resize_channel.new_slot_size = want;
    subspace::Response resp;
    int fds[kMaxFds];
    long nfd = 0;
    if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, pub->error)) {
      return 0;
    }
    if (resp.which != subspace::ResponseKind::ResizeChannel ||
        !resp.resize_channel.error.empty()) {
      set_err_str(pub->error, resp.resize_channel.error.empty()
                                  ? "resize failed"
                                  : resp.resize_channel.error);
      return 0;
    }
    pub->slot_size = resp.resize_channel.slot_size;
    if (resp.resize_channel.new_buffer_fd_index >= 0) {
      int fd = fd_at(fds, static_cast<size_t>(nfd),
                     resp.resize_channel.new_buffer_fd_index);
      int idx = resp.resize_channel.buffer_index;
      if (fd < 0 || idx < 0 || idx >= SUBSPACE_MAX_BUFFERS) {
        set_err(pub->error, "bad resize buffer");
        return 0;
      }
      pub->buffer_fds[idx] = fd;
      pub->buffers[idx] = nullptr;
      pub->buffer_sizes[idx] = 0;
      pub->buffer_slot_sizes[idx] = resp.resize_channel.slot_size;
      if (idx + 1 > pub->num_buffers) {
        pub->num_buffers = idx + 1;
      }
      if (!map_all_buffers(pub)) {
        return 0;
      }
    }
  }

  if (pub->num_buffers < 1) {
    set_err(pub->error, "no buffers");
    return 0;
  }
  const int buf_index = pub->num_buffers - 1;
  subspace::ops::FlatMem ccb_mem{static_cast<uint8_t*>(pub->ccb),
                                 pub->ccb_size};
  subspace::ops::FlatMem buf_mem{static_cast<uint8_t*>(pub->buffers[buf_index]),
                                 pub->buffer_sizes[buf_index]};
  const char* fail = nullptr;
  auto wait_slot = [&]() -> bool {
    if (!pub->reliable) {
      fail = "no free slots";
      return false;
    }
    if (pub->poll_fd < 0) {
      fail = "reliable publish: no poll fd";
      return false;
    }
    uint64_t junk = 0;
    if (read(pub->poll_fd, &junk, sizeof(junk)) < 0) {
      fail = "reliable publish wait failed";
      return false;
    }
    return true;
  };
  auto wake = [&]() { wake_subscribers(pub); };

  subspace::ops::PublishResult pr = subspace::ops::publish(
      ccb_mem, buf_mem, buf_index, pub->buffer_slot_sizes[buf_index], data, len,
      pub->reliable, pub->checksum_size, wait_slot, wake);
  if (!pr.ok) {
    set_err(pub->error, fail != nullptr ? fail : pr.error);
    return 0;
  }
  if (pr.retired_slot_id >= 0) {
    notify_retirement_fds(pub->retirement_fds, pub->num_retirement_fds,
                          pr.retired_slot_id);
  }
  set_err(pub->error, "");
  return pr.ordinal;
}

extern "C" size_t subspace_read(SubspaceSubscriber* sub, void* out, size_t cap,
                                bool wait) {
  if (sub == nullptr || out == nullptr) {
    return 0;
  }
  if (!subspace_subscriber_map(sub)) {
    return 0;
  }
  if (sub->subscriber_id < 0 ||
      sub->subscriber_id >= subspace::kDaveOsMaxSlotOwners) {
    set_err(sub->error, "bad subscriber id");
    return 0;
  }

  /* Remap if the CCB shows more buffers than we have mapped. */
  auto* ccb = static_cast<subspace::ChannelControlBlock*>(sub->ccb);
  if (ccb->num_buffers > sub->num_buffers && sub->channel_name[0] != '\0') {
    subspace::Request req;
    req.which = subspace::RequestKind::GetBuffers;
    req.get_buffers.channel_name = sub->channel_name;
    subspace::Response resp;
    int fds[kMaxFds];
    long nfd = 0;
    if (call_rpc(req, &resp, fds, kMaxFds, &nfd, sub->error) &&
        resp.which == subspace::ResponseKind::GetBuffers &&
        resp.get_buffers.error.empty()) {
      (void)apply_get_buffers(
          nullptr, sub->channel_name, sub->buffer_fds, sub->buffers,
          sub->buffer_sizes, sub->buffer_slot_sizes, &sub->num_buffers,
          &sub->slot_size, &sub->ccb, &sub->ccb_size, &sub->ccb_fd, &sub->bcb_fd,
          &sub->buffer_fd, &sub->buffer, &sub->buffer_size, &sub->num_slots,
          sub->error);
    }
  }

  subspace::ops::FlatMem ccb_mem{static_cast<uint8_t*>(sub->ccb),
                                 sub->ccb_size};
  const char* fail = nullptr;
  auto pick = [&](int buf_index, int64_t* slot_size,
                  subspace::ops::FlatMem* mem) -> bool {
    if (buf_index < 0 || buf_index >= sub->num_buffers || mem == nullptr ||
        slot_size == nullptr || sub->buffers[buf_index] == nullptr) {
      return false;
    }
    *slot_size = sub->buffer_slot_sizes[buf_index];
    mem->base = static_cast<uint8_t*>(sub->buffers[buf_index]);
    mem->size = sub->buffer_sizes[buf_index];
    return true;
  };
  auto wait_msg = [&]() -> bool {
    if (!wait) {
      fail = "no message";
      return false;
    }
    if (sub->poll_fd < 0) {
      fail = "no poll fd";
      return false;
    }
    uint64_t junk = 0;
    if (read(sub->poll_fd, &junk, sizeof(junk)) < 0) {
      fail = "poll read failed";
      return false;
    }
    /* Peer may have resized while we waited. */
    auto* hdr = static_cast<subspace::ChannelControlBlock*>(sub->ccb);
    if (hdr != nullptr && hdr->num_buffers > sub->num_buffers &&
        sub->channel_name[0] != '\0') {
      (void)apply_get_buffers(
          nullptr, sub->channel_name, sub->buffer_fds, sub->buffers,
          sub->buffer_sizes, sub->buffer_slot_sizes, &sub->num_buffers,
          &sub->slot_size, &sub->ccb, &sub->ccb_size, &sub->ccb_fd, &sub->bcb_fd,
          &sub->buffer_fd, &sub->buffer, &sub->buffer_size, &sub->num_slots,
          sub->error);
    }
    return true;
  };

  subspace::ops::ReadResult rr = subspace::ops::read_next(
      ccb_mem, pick, sub->subscriber_id, out, cap, wait_msg);
  if (!rr.ok) {
    if (rr.error != nullptr && std::strcmp(rr.error, "buffer not mapped") == 0 &&
        sub->channel_name[0] != '\0') {
      if (apply_get_buffers(nullptr, sub->channel_name, sub->buffer_fds,
                            sub->buffers, sub->buffer_sizes,
                            sub->buffer_slot_sizes, &sub->num_buffers,
                            &sub->slot_size, &sub->ccb, &sub->ccb_size,
                            &sub->ccb_fd, &sub->bcb_fd, &sub->buffer_fd,
                            &sub->buffer, &sub->buffer_size, &sub->num_slots,
                            sub->error)) {
        rr = subspace::ops::read_next(ccb_mem, pick, sub->subscriber_id, out,
                                      cap, []() { return false; });
      }
    }
  }
  if (!rr.ok) {
    if (rr.retired) {
      uint64_t one = 1;
      for (int i = 0; i < sub->num_pub_triggers; i++) {
        int fd = sub->pub_trigger_fds[i];
        if (fd >= 0) {
          (void)write(fd, &one, sizeof(one));
        }
      }
      notify_retirement_fds(sub->retirement_fds, sub->num_retirement_fds,
                            rr.retired_slot_id);
    }
    set_err(sub->error, fail != nullptr ? fail : rr.error);
    return 0;
  }
  if (rr.retired) {
    uint64_t one = 1;
    for (int i = 0; i < sub->num_pub_triggers; i++) {
      int fd = sub->pub_trigger_fds[i];
      if (fd >= 0) {
        (void)write(fd, &one, sizeof(one));
      }
    }
    notify_retirement_fds(sub->retirement_fds, sub->num_retirement_fds,
                          rr.retired_slot_id);
  }
  set_err(sub->error, "");
  return rr.length;
}
