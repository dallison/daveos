/*
 * Subspace userland client: native Phaser Request/Response over syscalls.
 * Shares kernel/subspace headers via -Ikernel.
 */

#include "subspace.h"

#include "kresult.h"
#include "proto/subspace.phaser.h"
#include "subspace/channel_ops.h"
#include "subspace/crc32.h"
#include "subspace/server_wire.h"
#include "subspace/shm_layout.h"

#include <davecc_daveos_syscalls.h>
#include <syscall.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* A subspace RPC installs every returned descriptor into this process.
 * Callers keep the ones they store; anything left in the array is a leak. */
static void close_installed_fds(int* fds, long nfd) {
  if (fds == nullptr || nfd <= 0) {
    return;
  }
  for (long i = 0; i < nfd; i++) {
    if (fds[i] >= 0) {
      (void)::close(fds[i]);
      fds[i] = -1;
    }
  }
}

/* Take ownership of one installed descriptor so a later sweep skips it. */
static int take_installed_fd(int* fds, long nfd, int32_t index) {
  if (fds == nullptr || index < 0 || static_cast<long>(index) >= nfd) {
    return -1;
  }
  int fd = fds[index];
  fds[index] = -1;
  return fd;
}

namespace {

constexpr size_t kWireMax = 16384;
constexpr size_t kMaxFds = SUBSPACE_MAX_FDS;
constexpr size_t kSplitSlotTableLen =
    static_cast<size_t>(SUBSPACE_MAX_BUFFERS) * SUBSPACE_MAX_SLOTS;

inline size_t split_slot_index(int buf_index, int slot_id) {
  return static_cast<size_t>(buf_index) * SUBSPACE_MAX_SLOTS +
         static_cast<size_t>(slot_id);
}

inline const subspace::ChannelCounters* publisher_counters(
    const SubspacePublisher* pub) {
  if (pub == nullptr || pub->scb == nullptr || pub->channel_id < 0 ||
      pub->channel_id >= subspace::kMaxChannels) {
    return nullptr;
  }
  return &static_cast<const subspace::SystemControlBlock*>(pub->scb)
              ->counters[pub->channel_id];
}

template <class T>
bool ensure_split_slot_table(T* x) {
  if (x->split_slot_payloads != nullptr) {
    return true;
  }
  x->split_slot_payloads =
      static_cast<void**>(std::calloc(kSplitSlotTableLen, sizeof(void*)));
  x->split_slot_handles = static_cast<uintptr_t*>(
      std::calloc(kSplitSlotTableLen, sizeof(uintptr_t)));
  x->split_slot_private =
      static_cast<void**>(std::calloc(kSplitSlotTableLen, sizeof(void*)));
  if (x->split_slot_payloads == nullptr || x->split_slot_handles == nullptr ||
      x->split_slot_private == nullptr) {
    std::free(x->split_slot_payloads);
    std::free(x->split_slot_handles);
    std::free(x->split_slot_private);
    x->split_slot_payloads = nullptr;
    x->split_slot_handles = nullptr;
    x->split_slot_private = nullptr;
    return false;
  }
  return true;
}

template <class T>
void free_split_slot_table(T* x) {
  std::free(x->split_slot_payloads);
  std::free(x->split_slot_handles);
  std::free(x->split_slot_private);
  x->split_slot_payloads = nullptr;
  x->split_slot_handles = nullptr;
  x->split_slot_private = nullptr;
}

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

int fd_at(const int* fds, size_t n, int32_t index) {
  if (index < 0 || static_cast<size_t>(index) >= n) {
    return -1;
  }
  return fds[index];
}

bool call_rpc(const subspace::phaser::Request& req,
              subspace::phaser::Response* resp, int* fds, size_t fds_cap,
              long* nfd_out, char* err) {
  subspace::ServerWire<subspace::DynamicServerWireBuffers> wire;
  auto n = wire.Serialize(req);
  if (!n) {
    set_err(err, "serialize failed");
    return false;
  }
  char resp_wire[kWireMax];
  std::memset(resp_wire, 0, sizeof(resp_wire));
  for (size_t i = 0; i < fds_cap; i++) {
    fds[i] = -1;
  }
  long nfd = sys_subspace_call(wire.Payload(), *n, resp_wire, sizeof(resp_wire),
                               fds, fds_cap);
  if (nfd < 0) {
    set_err(err, "SUBSPACE_CALL failed");
    return false;
  }
  if (!subspace::ServerWire<subspace::DynamicServerWireBuffers>::Decode(
           resp_wire, sizeof(resp_wire), *resp)) {
    close_installed_fds(fds, nfd);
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
  client->scb = nullptr;
  client->scb_size = 0;
  (void)name;

  char resp_wire[kWireMax];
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

  subspace::phaser::Response resp;
  if (!subspace::ServerWire<subspace::DynamicServerWireBuffers>::Decode(
           resp_wire, sizeof(resp_wire), resp) ||
      !resp.has_init()) {
    client->session_id = sid;
    client->scb_fd = fds[0];
    set_err(client->error, "bad Init response");
    return client->scb_fd >= 0;
  }
  const auto& init = resp.init();
  if (!init.error().empty()) {
    set_err(client->error, std::string(init.error()).c_str());
    client->session_id = sid;
    return false;
  }
  client->session_id = init.session_id() != 0 ? init.session_id() : sid;
  client->scb_fd = fd_at(fds, kMaxFds, init.scb_fd_index());
  if (client->scb_fd < 0 && fds[0] >= 0) {
    client->scb_fd = fds[0];
  }
  if (client->scb_fd >= 0) {
    const size_t scb_bytes = subspace::ScbSizeBytes();
    void* mapped =
        mmap(nullptr, scb_bytes, PROT_READ | PROT_WRITE, MAP_SHARED,
             client->scb_fd, 0);
    if (mapped == MAP_FAILED) {
      set_err(client->error, "scb mmap failed");
      return false;
    }
    client->scb = mapped;
    client->scb_size = scb_bytes;
  }
  set_err(client->error, "");
  return client->scb_fd >= 0 && client->scb != nullptr;
}

extern "C" bool subspace_client_close(SubspaceClient* client) {
  if (client == nullptr) {
    return false;
  }
  (void)sys_subspace_close(client->session_id);
  if (client->scb != nullptr && client->scb_size > 0) {
    (void)munmap(client->scb, client->scb_size);
    client->scb = nullptr;
    client->scb_size = 0;
  }
  if (client->scb_fd >= 0) {
    (void)::close(client->scb_fd);
    client->scb_fd = -1;
  }
  client->session_id = 0;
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
  out->pending_slot_id = -1;
  out->pending_buffer_index = -1;
  out->pending_buffer = nullptr;
  out->pending_capacity = 0;
  out->max_outstanding_slot_leases =
      opts->max_outstanding_slot_leases > 0 ? opts->max_outstanding_slot_leases
                                            : 1;
  if (out->max_outstanding_slot_leases > SUBSPACE_MAX_OUTSTANDING_LEASES) {
    out->max_outstanding_slot_leases = SUBSPACE_MAX_OUTSTANDING_LEASES;
  }
  out->num_leases = 0;
  out->next_lease_id = 1;
  for (int i = 0; i < SUBSPACE_MAX_OUTSTANDING_LEASES; i++) {
    out->lease_ids[i] = 0;
    out->lease_slot_ids[i] = -1;
    out->lease_buffer_indexes[i] = -1;
    out->lease_buffers[i] = nullptr;
    out->lease_capacities[i] = 0;
  }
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

  subspace::phaser::Request req;
  auto* cmd = req.mutable_create_publisher();
  cmd->set_channel_name(channel);
  cmd->set_num_slots(opts->num_slots);
  cmd->set_slot_size(opts->slot_size);
  cmd->set_is_local(true);
  cmd->set_is_reliable(opts->reliable);
  cmd->set_is_fixed_size(opts->fixed_size);
  cmd->set_checksum_size(opts->checksum_size);
  cmd->set_metadata_size(opts->metadata_size);
  cmd->set_max_slot_size(opts->max_slot_size);
  cmd->set_notify_retirement(opts->notify_retirement);
  cmd->set_max_outstanding_slot_leases(out->max_outstanding_slot_leases);
  cmd->set_use_split_buffers(opts->use_split_buffers);
  out->use_split_buffers = opts->use_split_buffers;
  out->split_callbacks = opts->split_callbacks;
  for (int i = 0; i < SUBSPACE_MAX_BUFFERS; i++) {
    out->payload_fds[i] = -1;
  }

  subspace::phaser::Response resp;
  int fds[kMaxFds];
  long nfd = 0;
  if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, out->error)) {
    return false;
  }
  if (!resp.has_create_publisher()) {
    set_err(out->error, "unexpected response kind");
    return false;
  }
  const auto& r = resp.create_publisher();
  if (!r.error().empty()) {
    set_err(out->error, std::string(r.error()).c_str());
    return false;
  }

  out->channel_id = r.channel_id();
  out->publisher_id = r.publisher_id();
  out->num_slots = r.num_slots();
  out->slot_size = opts->slot_size;
  out->reliable = opts->reliable;
  out->fixed_size = opts->fixed_size;
  out->checksum_size = r.checksum_size() > 0 ? r.checksum_size()
                                            : opts->checksum_size;
  out->metadata_size = r.metadata_size() > 0 ? r.metadata_size()
                                            : opts->metadata_size;
  out->prefix_size =
      subspace::ChannelPrefixSize(out->checksum_size, out->metadata_size);
  out->activate = opts->activate;
  out->max_slot_size = opts->max_slot_size;
  out->scb = client->scb;
  out->ccb_fd = fd_at(fds, static_cast<size_t>(nfd), r.ccb_fd_index());
  out->bcb_fd = fd_at(fds, static_cast<size_t>(nfd), r.bcb_fd_index());
  out->poll_fd = fd_at(fds, static_cast<size_t>(nfd), r.pub_poll_fd_index());
  out->trigger_fd =
      fd_at(fds, static_cast<size_t>(nfd), r.pub_trigger_fd_index());
  out->retirement_fd =
      fd_at(fds, static_cast<size_t>(nfd), r.retirement_fd_index());
  out->num_sub_triggers = 0;
  for (int32_t idx : r.sub_trigger_fd_indexes_as_span()) {
    if (out->num_sub_triggers >= SUBSPACE_MAX_FDS) {
      break;
    }
    int fd = fd_at(fds, static_cast<size_t>(nfd), idx);
    if (fd >= 0) {
      out->sub_trigger_fds[out->num_sub_triggers++] = fd;
    }
  }
  out->num_retirement_fds = 0;
  for (int32_t idx : r.retirement_fd_indexes_as_span()) {
    if (out->num_retirement_fds >= SUBSPACE_MAX_FDS) {
      break;
    }
    int fd = fd_at(fds, static_cast<size_t>(nfd), idx);
    if (fd >= 0) {
      out->retirement_fds[out->num_retirement_fds++] = fd;
    }
  }
  out->use_split_buffers = r.use_split_buffers() || opts->use_split_buffers;
  if (nfd > 0) {
    if (out->use_split_buffers && nfd >= 2) {
      out->buffer_fd = fds[nfd - 2];
      out->payload_fds[0] = fds[nfd - 1];
    } else {
      out->buffer_fd = fds[nfd - 1];
    }
    out->buffer_fds[0] = out->buffer_fd;
    out->buffer_slot_sizes[0] = opts->slot_size;
    out->num_buffers = out->buffer_fd >= 0 ? 1 : 0;
  }
  set_err(out->error, "");
  return out->ccb_fd >= 0 && out->buffer_fd >= 0;
}

extern "C" bool subspace_create_subscriber_opts(
    SubspaceClient* client, const char* channel,
    const SubspaceSubscriberOptions* opts, SubspaceSubscriber* out) {
  if (client == nullptr || channel == nullptr || opts == nullptr ||
      out == nullptr) {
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
  out->held_slot_id = -1;
  out->held_buffer_index = -1;
  out->split_callbacks = opts->split_callbacks;
  for (int i = 0; i < SUBSPACE_MAX_BUFFERS; i++) {
    out->buffer_fds[i] = -1;
    out->buffers[i] = nullptr;
    out->buffer_sizes[i] = 0;
    out->buffer_slot_sizes[i] = 0;
    out->payload_fds[i] = -1;
  }
  for (int i = 0; i < SUBSPACE_MAX_FDS; i++) {
    out->retirement_fds[i] = -1;
  }
  std::strncpy(out->channel_name, channel, sizeof(out->channel_name) - 1);

  subspace::phaser::Request req;
  auto* cmd = req.mutable_create_subscriber();
  cmd->set_channel_name(channel);
  cmd->set_is_reliable(opts->reliable);
  cmd->set_is_local(true);

  subspace::phaser::Response resp;
  int fds[kMaxFds];
  long nfd = 0;
  if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, out->error)) {
    return false;
  }
  if (!resp.has_create_subscriber()) {
    set_err(out->error, "unexpected response kind");
    return false;
  }
  const auto& r = resp.create_subscriber();
  if (!r.error().empty()) {
    set_err(out->error, std::string(r.error()).c_str());
    return false;
  }

  out->channel_id = r.channel_id();
  out->subscriber_id = r.subscriber_id();
  out->num_slots = r.num_slots();
  out->slot_size = r.slot_size();
  out->reliable = opts->reliable;
  out->checksum_size = r.checksum_size();
  out->metadata_size = r.metadata_size();
  out->prefix_size =
      subspace::ChannelPrefixSize(out->checksum_size, out->metadata_size);
  out->verify_checksum = opts->checksum;
  out->pass_checksum_errors = opts->pass_checksum_errors;
  out->pass_activation = opts->pass_activation;
  out->use_split_buffers = r.use_split_buffers();
  out->ccb_fd = fd_at(fds, static_cast<size_t>(nfd), r.ccb_fd_index());
  out->bcb_fd = fd_at(fds, static_cast<size_t>(nfd), r.bcb_fd_index());
  out->trigger_fd = fd_at(fds, static_cast<size_t>(nfd), r.trigger_fd_index());
  out->poll_fd = fd_at(fds, static_cast<size_t>(nfd), r.poll_fd_index());
  out->num_pub_triggers = 0;
  for (int32_t idx : r.reliable_pub_trigger_fd_indexes_as_span()) {
    if (out->num_pub_triggers >= SUBSPACE_MAX_FDS) {
      break;
    }
    int fd = fd_at(fds, static_cast<size_t>(nfd), idx);
    if (fd >= 0) {
      out->pub_trigger_fds[out->num_pub_triggers++] = fd;
    }
  }
  out->num_retirement_fds = 0;
  for (int32_t idx : r.retirement_fd_indexes_as_span()) {
    if (out->num_retirement_fds >= SUBSPACE_MAX_FDS) {
      break;
    }
    int fd = fd_at(fds, static_cast<size_t>(nfd), idx);
    if (fd >= 0) {
      out->retirement_fds[out->num_retirement_fds++] = fd;
    }
  }
  if (nfd > 0 && out->ccb_fd >= 0) {
    if (out->use_split_buffers && nfd >= 2) {
      out->buffer_fd = fds[nfd - 2];
      out->payload_fds[0] = fds[nfd - 1];
    } else {
      out->buffer_fd = fds[nfd - 1];
      if (out->buffer_fd == out->poll_fd || out->buffer_fd == out->trigger_fd ||
          out->buffer_fd == out->ccb_fd || out->buffer_fd == out->bcb_fd) {
        out->buffer_fd = -1;
      }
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

extern "C" bool subspace_create_subscriber(SubspaceClient* client,
                                           const char* channel, bool reliable,
                                           SubspaceSubscriber* out) {
  SubspaceSubscriberOptions opts{};
  opts.reliable = reliable;
  return subspace_create_subscriber_opts(client, channel, &opts, out);
}

namespace {

template <class T>
void init_private_end(const SubspacePrivateChannel& ch, T* x) {
  std::memset(x, 0, sizeof(*x));
  x->bcb_fd = x->trigger_fd = -1;
  for (int i = 0; i < SUBSPACE_MAX_BUFFERS; i++) {
    x->buffer_fds[i] = -1;
    x->payload_fds[i] = -1;
  }
  for (int i = 0; i < SUBSPACE_MAX_FDS; i++) {
    x->retirement_fds[i] = -1;
  }
  x->num_slots = ch.num_slots;
  x->slot_size = ch.slot_size;
  x->reliable = true;
  x->prefix_size = subspace::ChannelPrefixSize(0, 0);
  x->ccb_fd = ch.ccb_fd;
  x->poll_fd = ch.poll_fd;
  x->buffer_fd = x->buffer_fds[0] = ch.buffer_fd;
  x->buffer_slot_sizes[0] = ch.slot_size;
  x->num_buffers = 1;
}

/* The server's counters do not cover private channels. A reliable publisher
 * needs them to know that a subscriber exists, or it reuses unread slots. */
void* private_counters() {
  static subspace::SystemControlBlock* scb = [] {
    auto* p = static_cast<subspace::SystemControlBlock*>(
        std::calloc(1, sizeof(subspace::SystemControlBlock)));
    if (p != nullptr) {
      p->counters[0].num_reliable_subs = 1;
      p->counters[0].num_subs = 1;
    }
    return p;
  }();
  return scb;
}

}  // namespace

static bool attach_publisher_impl(const SubspacePrivateChannel* channel,
                                  int32_t leases, SubspacePublisher* out) {
  if (channel == nullptr || out == nullptr) {
    return false;
  }
  init_private_end(*channel, out);
  out->publisher_id = channel->user_id;
  out->fixed_size = true;
  out->retirement_fd = -1;
  out->pending_slot_id = -1;
  out->pending_buffer_index = -1;
  if (leases < 1) {
    leases = 1;
  }
  if (leases > SUBSPACE_MAX_OUTSTANDING_LEASES) {
    leases = SUBSPACE_MAX_OUTSTANDING_LEASES;
  }
  out->max_outstanding_slot_leases = leases;
  out->next_lease_id = 1;
  for (int i = 0; i < SUBSPACE_MAX_OUTSTANDING_LEASES; i++) {
    out->lease_slot_ids[i] = -1;
    out->lease_buffer_indexes[i] = -1;
  }
  out->channel_id = 0;
  out->scb = private_counters();
  if (out->scb == nullptr || !subspace_publisher_map(out)) {
    subspace_publisher_close(out);
    return false;
  }
  return true;
}

extern "C" bool subspace_attach_publisher(const SubspacePrivateChannel* channel,
                                          SubspacePublisher* out) {
  return attach_publisher_impl(channel, 1, out);
}

extern "C" bool subspace_attach_publisher_leases(
    const SubspacePrivateChannel* channel, int32_t max_leases,
    SubspacePublisher* out) {
  return attach_publisher_impl(channel, max_leases, out);
}

extern "C" bool subspace_attach_subscriber(
    const SubspacePrivateChannel* channel, SubspaceSubscriber* out) {
  if (channel == nullptr || out == nullptr) {
    return false;
  }
  init_private_end(*channel, out);
  out->subscriber_id = channel->user_id;
  out->held_slot_id = -1;
  out->held_buffer_index = -1;
  if (!subspace_subscriber_map(out)) {
    subspace_subscriber_close(out);
    return false;
  }
  return true;
}

extern "C" bool subspace_remove_publisher(SubspaceClient* client,
                                          const char* channel, int publisher_id,
                                          char* error_out) {
  if (client == nullptr || channel == nullptr) {
    return false;
  }
  subspace::phaser::Request req;
  auto* cmd = req.mutable_remove_publisher();
  cmd->set_channel_name(channel);
  cmd->set_publisher_id(publisher_id);
  subspace::phaser::Response resp;
  int fds[kMaxFds];
  long nfd = 0;
  char err[SUBSPACE_MAX_ERROR]{};
  if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, err)) {
    set_err(error_out, err);
    return false;
  }
  if (!resp.has_remove_publisher()) {
    set_err(error_out, "unexpected response kind");
    return false;
  }
  if (!resp.remove_publisher().error().empty()) {
    set_err(error_out, std::string(resp.remove_publisher().error()).c_str());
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
  subspace::phaser::Request req;
  auto* cmd = req.mutable_remove_subscriber();
  cmd->set_channel_name(channel);
  cmd->set_subscriber_id(subscriber_id);
  subspace::phaser::Response resp;
  int fds[kMaxFds];
  long nfd = 0;
  char err[SUBSPACE_MAX_ERROR]{};
  if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, err)) {
    set_err(error_out, err);
    return false;
  }
  if (!resp.has_remove_subscriber()) {
    set_err(error_out, "unexpected response kind");
    return false;
  }
  if (!resp.remove_subscriber().error().empty()) {
    set_err(error_out, std::string(resp.remove_subscriber().error()).c_str());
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
  subspace::phaser::Request req;
  req.mutable_get_channel_info()->set_channel_name(channel);
  subspace::phaser::Response resp;
  int fds[kMaxFds];
  long nfd = 0;
  char err[SUBSPACE_MAX_ERROR]{};
  if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, err)) {
    set_err(error_out, err);
    return false;
  }
  if (!resp.has_get_channel_info()) {
    set_err(error_out, "unexpected response kind");
    return false;
  }
  const auto& info_resp = resp.get_channel_info();
  if (!info_resp.error().empty()) {
    set_err(error_out, std::string(info_resp.error()).c_str());
    return false;
  }
  if (info_resp.channels().Size() == 0) {
    set_err(error_out, "no such channel");
    return false;
  }
  const auto info = info_resp.channels(0);
  if (num_pubs != nullptr) {
    *num_pubs = info.num_pubs();
  }
  if (num_subs != nullptr) {
    *num_subs = info.num_subs();
  }
  set_err(error_out, "");
  return true;
}

extern "C" bool subspace_get_triggers(SubspaceClient* client, const char* channel,
                                      SubspacePublisher* pub, char* error_out) {
  if (client == nullptr || channel == nullptr || pub == nullptr) {
    return false;
  }
  subspace::phaser::Request req;
  req.mutable_get_triggers()->set_channel_name(channel);
  subspace::phaser::Response resp;
  int fds[kMaxFds];
  long nfd = 0;
  char err[SUBSPACE_MAX_ERROR]{};
  if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, err)) {
    set_err(error_out, err);
    return false;
  }
  /* The server dups every publisher trigger, every subscriber trigger, and
   * every retirement pipe into this process. This publisher only keeps the
   * subscriber triggers (to wake them) and the retirement write ends. The
   * publisher triggers are for subscribers; leaving those dups open leaked
   * one eventfd per publisher on every refresh, and GetMessageBuffer
   * refreshes before each publish. */
  if (!resp.has_get_triggers()) {
    close_installed_fds(fds, nfd);
    set_err(error_out, "unexpected response kind");
    return false;
  }
  const auto& trig = resp.get_triggers();
  if (!trig.error().empty()) {
    close_installed_fds(fds, nfd);
    set_err(error_out, std::string(trig.error()).c_str());
    return false;
  }
  for (int i = 0; i < pub->num_sub_triggers; i++) {
    if (pub->sub_trigger_fds[i] >= 0) {
      (void)::close(pub->sub_trigger_fds[i]);
      pub->sub_trigger_fds[i] = -1;
    }
  }
  pub->num_sub_triggers = 0;
  for (int32_t idx : trig.sub_trigger_fd_indexes_as_span()) {
    int fd = take_installed_fd(fds, nfd, idx);
    if (fd < 0) {
      continue;
    }
    if (pub->num_sub_triggers >= SUBSPACE_MAX_FDS) {
      (void)::close(fd);
      continue;
    }
    pub->sub_trigger_fds[pub->num_sub_triggers++] = fd;
  }
  for (int i = 0; i < pub->num_retirement_fds; i++) {
    if (pub->retirement_fds[i] >= 0) {
      (void)::close(pub->retirement_fds[i]);
      pub->retirement_fds[i] = -1;
    }
  }
  pub->num_retirement_fds = 0;
  for (int32_t idx : trig.retirement_fd_indexes_as_span()) {
    int fd = take_installed_fd(fds, nfd, idx);
    if (fd < 0) {
      continue;
    }
    if (pub->num_retirement_fds >= SUBSPACE_MAX_FDS) {
      (void)::close(fd);
      continue;
    }
    pub->retirement_fds[pub->num_retirement_fds++] = fd;
  }
  close_installed_fds(fds, nfd);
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
void clear_split_slot_table(T* x, int buf_index) {
  if (x->split_slot_payloads == nullptr || buf_index < 0 ||
      buf_index >= SUBSPACE_MAX_BUFFERS) {
    return;
  }
  for (int s = 0; s < SUBSPACE_MAX_SLOTS; s++) {
    const size_t ix = split_slot_index(buf_index, s);
    x->split_slot_payloads[ix] = nullptr;
    x->split_slot_handles[ix] = 0;
    x->split_slot_private[ix] = nullptr;
  }
}

template <class T>
bool install_split_payloads(T* x, bool is_publisher) {
  if (!x->use_split_buffers) {
    return true;
  }
  if (x->num_slots < 1 || x->num_slots > SUBSPACE_MAX_SLOTS) {
    set_err(x->error, "bad slot count for split");
    return false;
  }
  if (!ensure_split_slot_table(x)) {
    set_err(x->error, "split slot table alloc failed");
    return false;
  }
  for (int i = 0; i < x->num_buffers; i++) {
    if (x->buffer_slot_sizes[i] <= 0) {
      x->buffer_slot_sizes[i] = x->slot_size;
    }
    const bool have_allocate =
        is_publisher && x->split_callbacks.allocate != nullptr;
    const bool have_map = x->split_callbacks.map != nullptr;
    if (have_allocate || have_map) {
      /* Callback path: allocate/map each slot; publish handles into prefix. */
      auto* prefix = static_cast<uint8_t*>(x->buffers[i]);
      if (prefix == nullptr) {
        set_err(x->error, "split prefix not mapped");
        return false;
      }
      auto* handles = reinterpret_cast<uint64_t*>(
          prefix + subspace::SplitHandleTableOffset(x->num_slots,
                                                    x->prefix_size));
      for (int s = 0; s < x->num_slots; s++) {
        const size_t ix = split_slot_index(i, s);
        if (x->split_slot_payloads[ix] != nullptr) {
          continue;
        }
        SubspaceSplitBufferInfo info{};
        info.channel_name = x->channel_name;
        info.session_id = 0;
        info.buffer_index = static_cast<uint32_t>(i);
        info.slot_id = static_cast<uint32_t>(s);
        info.is_prefix = false;
        info.full_size = static_cast<uint64_t>(x->buffer_slot_sizes[i]);
        info.allocation_size = info.full_size;
        info.handle = handles[s];
        SubspaceSplitBufferMapping mapping{};
        bool ok = false;
        if (have_allocate && handles[s] == 0) {
          ok = x->split_callbacks.allocate(&info, &mapping,
                                           x->split_callbacks.user_data);
          if (ok) {
            handles[s] = mapping.handle != 0
                             ? mapping.handle
                             : reinterpret_cast<uintptr_t>(mapping.address);
          }
        } else if (have_map || handles[s] != 0) {
          info.handle = handles[s];
          if (have_map) {
            ok = x->split_callbacks.map(&info, &mapping,
                                        x->split_callbacks.user_data);
          } else {
            mapping.address = reinterpret_cast<void*>(handles[s]);
            mapping.handle = handles[s];
            mapping.size = static_cast<size_t>(x->buffer_slot_sizes[i]);
            ok = mapping.address != nullptr;
          }
        } else {
          set_err(x->error, "split payload callback missing");
          return false;
        }
        if (!ok || mapping.address == nullptr) {
          set_err(x->error, "split payload allocate/map failed");
          return false;
        }
        x->split_slot_payloads[ix] = mapping.address;
        x->split_slot_handles[ix] = mapping.handle;
        x->split_slot_private[ix] = mapping.private_data;
      }
      continue;
    }
    /* Default: mmap kernel payload arena and index by slot. */
    if (x->payloads[i] != nullptr) {
      for (int s = 0; s < x->num_slots; s++) {
        x->split_slot_payloads[split_slot_index(i, s)] =
            static_cast<uint8_t*>(x->payloads[i]) +
            subspace::SplitPayloadOffset(x->buffer_slot_sizes[i], s);
      }
      continue;
    }
    if (x->payload_fds[i] < 0) {
      set_err(x->error, "missing payload fd");
      return false;
    }
    if (!map_fd(x->payload_fds[i], &x->payloads[i], &x->payload_sizes[i],
                x->error)) {
      return false;
    }
    for (int s = 0; s < x->num_slots; s++) {
      x->split_slot_payloads[split_slot_index(i, s)] =
          static_cast<uint8_t*>(x->payloads[i]) +
          subspace::SplitPayloadOffset(x->buffer_slot_sizes[i], s);
    }
  }
  return true;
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
    if (!x->use_split_buffers && x->buffer_slot_sizes[i] <= 0 &&
        x->num_slots > 0 && x->buffer_sizes[i] > 0) {
      size_t stride = x->buffer_sizes[i] / static_cast<size_t>(x->num_slots);
      const size_t prefix =
          x->prefix_size > 0 ? static_cast<size_t>(x->prefix_size)
                             : subspace::kMessagePrefixSize;
      if (stride > prefix) {
        x->buffer_slot_sizes[i] = static_cast<int64_t>(stride - prefix);
      }
    }
  }
  sync_newest_buffer_alias(x);
  return true;
}

template <class T>
bool apply_get_buffers_to(SubspaceClient* /*client*/, T* x) {
  char* err = x->error;
  subspace::phaser::Request req;
  // char[] -> char* would pick PayloadBuffer::SetString's Str template.
  req.mutable_get_buffers()->set_channel_name(std::string_view(x->channel_name));
  subspace::phaser::Response resp;
  int fds[kMaxFds];
  long nfd = 0;
  if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, err)) {
    return false;
  }
  if (!resp.has_get_buffers()) {
    set_err(err, "unexpected response kind");
    return false;
  }
  const auto& bufs = resp.get_buffers();
  if (!bufs.error().empty()) {
    set_err(err, std::string(bufs.error()).c_str());
    return false;
  }
  x->slot_size = bufs.slot_size();
  x->use_split_buffers = bufs.use_split_buffers();
  x->checksum_size = bufs.checksum_size();
  x->metadata_size = bufs.metadata_size();
  x->prefix_size =
      subspace::ChannelPrefixSize(x->checksum_size, x->metadata_size);
  int n = bufs.num_buffers();
  if (n < 0 || n > SUBSPACE_MAX_BUFFERS) {
    set_err(err, "bad buffer count");
    return false;
  }
  const size_t npay = bufs.payload_fd_indexes_size();
  for (int i = 0; i < n; i++) {
    int fd = fd_at(fds, static_cast<size_t>(nfd),
                   bufs.buffer_fd_indexes(static_cast<size_t>(i)));
    if (fd < 0) {
      set_err(err, "bad buffer fd");
      return false;
    }
    if (i < x->num_buffers && x->buffer_fds[i] == fd &&
        x->buffers[i] != nullptr) {
      /* keep */
    } else {
      if (i < x->num_buffers && x->buffers[i] != nullptr &&
          x->buffer_sizes[i] > 0) {
        (void)munmap(x->buffers[i], x->buffer_sizes[i]);
        x->buffers[i] = nullptr;
        x->buffer_sizes[i] = 0;
      }
      if (i < x->num_buffers && x->buffer_fds[i] >= 0 &&
          x->buffer_fds[i] != fd) {
        (void)::close(x->buffer_fds[i]);
      }
      x->buffer_fds[i] = fd;
      if (!map_fd(fd, &x->buffers[i], &x->buffer_sizes[i], err)) {
        return false;
      }
    }
    if (!x->use_split_buffers && x->num_slots > 0 && x->buffer_sizes[i] > 0) {
      size_t stride = x->buffer_sizes[i] / static_cast<size_t>(x->num_slots);
      const size_t prefix =
          x->prefix_size > 0 ? static_cast<size_t>(x->prefix_size)
                             : subspace::kMessagePrefixSize;
      if (stride > prefix) {
        x->buffer_slot_sizes[i] = static_cast<int64_t>(stride - prefix);
      }
    } else if (x->use_split_buffers) {
      x->buffer_slot_sizes[i] = x->slot_size;
    }
    if (x->use_split_buffers && static_cast<size_t>(i) < npay) {
      int pfd = fd_at(fds, static_cast<size_t>(nfd),
                      bufs.payload_fd_indexes(static_cast<size_t>(i)));
      if (pfd >= 0) {
        if (i < x->num_buffers && x->payload_fds[i] >= 0 &&
            x->payload_fds[i] != pfd) {
          if (x->payloads[i] != nullptr && x->payload_sizes[i] > 0) {
            (void)munmap(x->payloads[i], x->payload_sizes[i]);
            x->payloads[i] = nullptr;
            x->payload_sizes[i] = 0;
          }
          (void)::close(x->payload_fds[i]);
          clear_split_slot_table(x, i);
        }
        x->payload_fds[i] = pfd;
      }
    }
  }
  x->num_buffers = n;
  sync_newest_buffer_alias(x);
  return true;
}

}  // namespace

namespace {

void close_one(int* fd) {
  if (fd != nullptr && *fd >= 0) {
    (void)::close(*fd);
    *fd = -1;
  }
}

void unmap_one(void** addr, size_t* size) {
  if (addr != nullptr && *addr != nullptr && size != nullptr && *size > 0) {
    (void)munmap(*addr, *size);
    *addr = nullptr;
    *size = 0;
  }
}

}  // namespace

extern "C" void subspace_publisher_close(SubspacePublisher* pub) {
  if (pub == nullptr) {
    return;
  }
  subspace_cancel_publish(pub);
  if (pub->ccb != nullptr) {
    subspace::ops::FlatMem ccb_mem{static_cast<uint8_t*>(pub->ccb),
                                   pub->ccb_size};
    for (int i = 0; i < pub->num_leases; i++) {
      if (pub->lease_slot_ids[i] >= 0) {
        subspace::ops::abandon_slot(ccb_mem, pub->lease_slot_ids[i], pub->publisher_id);
      }
      pub->lease_ids[i] = 0;
      pub->lease_slot_ids[i] = -1;
      pub->lease_buffers[i] = nullptr;
    }
    pub->num_leases = 0;
  }
  unmap_one(&pub->ccb, &pub->ccb_size);
  for (int i = 0; i < pub->num_buffers; i++) {
    unmap_one(&pub->buffers[i], &pub->buffer_sizes[i]);
    close_one(&pub->buffer_fds[i]);
    pub->buffer_slot_sizes[i] = 0;
    unmap_one(&pub->payloads[i], &pub->payload_sizes[i]);
    close_one(&pub->payload_fds[i]);
  }
  free_split_slot_table(pub);
  pub->num_buffers = 0;
  pub->buffer = nullptr;
  pub->buffer_size = 0;
  /* When mapped, buffer_fd aliases buffer_fds[n-1] (already closed). */
  if (pub->buffer_fd >= 0) {
    bool aliased = false;
    for (int i = 0; i < SUBSPACE_MAX_BUFFERS; i++) {
      if (pub->buffer_fds[i] == pub->buffer_fd) {
        aliased = true;
        break;
      }
    }
    if (!aliased) {
      close_one(&pub->buffer_fd);
    } else {
      pub->buffer_fd = -1;
    }
  }
  close_one(&pub->ccb_fd);
  close_one(&pub->bcb_fd);
  close_one(&pub->poll_fd);
  close_one(&pub->trigger_fd);
  close_one(&pub->retirement_fd);
  for (int i = 0; i < pub->num_sub_triggers; i++) {
    close_one(&pub->sub_trigger_fds[i]);
  }
  pub->num_sub_triggers = 0;
  for (int i = 0; i < pub->num_retirement_fds; i++) {
    close_one(&pub->retirement_fds[i]);
  }
  pub->num_retirement_fds = 0;
}

extern "C" void subspace_subscriber_close(SubspaceSubscriber* sub) {
  if (sub == nullptr) {
    return;
  }
  if (sub->held_slot_id >= 0) {
    SubspaceMessage msg{};
    msg.slot_id = sub->held_slot_id;
    (void)subspace_release_message(sub, &msg);
  }
  unmap_one(&sub->ccb, &sub->ccb_size);
  for (int i = 0; i < sub->num_buffers; i++) {
    unmap_one(&sub->buffers[i], &sub->buffer_sizes[i]);
    close_one(&sub->buffer_fds[i]);
    sub->buffer_slot_sizes[i] = 0;
    unmap_one(&sub->payloads[i], &sub->payload_sizes[i]);
    close_one(&sub->payload_fds[i]);
  }
  free_split_slot_table(sub);
  sub->num_buffers = 0;
  sub->buffer = nullptr;
  sub->buffer_size = 0;
  if (sub->buffer_fd >= 0) {
    bool aliased = false;
    for (int i = 0; i < SUBSPACE_MAX_BUFFERS; i++) {
      if (sub->buffer_fds[i] == sub->buffer_fd) {
        aliased = true;
        break;
      }
    }
    if (!aliased) {
      close_one(&sub->buffer_fd);
    } else {
      sub->buffer_fd = -1;
    }
  }
  close_one(&sub->ccb_fd);
  close_one(&sub->bcb_fd);
  close_one(&sub->poll_fd);
  close_one(&sub->trigger_fd);
  for (int i = 0; i < sub->num_pub_triggers; i++) {
    close_one(&sub->pub_trigger_fds[i]);
  }
  sub->num_pub_triggers = 0;
  for (int i = 0; i < sub->num_retirement_fds; i++) {
    close_one(&sub->retirement_fds[i]);
  }
  sub->num_retirement_fds = 0;
}

void on_slot_retired_pub(SubspacePublisher* pub, int slot_id);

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
  if (ccb->version != subspace::kChannelControlBlockVersion) {
    set_err(pub->error, "unexpected CCB version");
    return false;
  }
  if (pub->num_slots <= 0) {
    pub->num_slots = ccb->num_slots;
  }
  if (pub->num_buffers < 1 && pub->buffer_fd >= 0) {
    pub->buffer_fds[0] = pub->buffer_fd;
    pub->buffer_slot_sizes[0] = pub->slot_size;
    pub->num_buffers = 1;
  }
  if (!map_all_buffers(pub)) {
    return false;
  }
  if (!install_split_payloads(pub, /*is_publisher=*/true)) {
    return false;
  }
  if (pub->prefix_size <= 0) {
    pub->prefix_size =
        subspace::ChannelPrefixSize(pub->checksum_size, pub->metadata_size);
  }
  if ((pub->reliable || pub->activate) && pub->num_buffers >= 1) {
    const int buf_index = pub->num_buffers - 1;
    subspace::ops::FlatMem ccb_mem{static_cast<uint8_t*>(pub->ccb),
                                   pub->ccb_size};
    subspace::ops::FlatMem buf_mem{
        static_cast<uint8_t*>(pub->buffers[buf_index]),
        pub->buffer_sizes[buf_index]};
    auto wait_slot = [&]() -> bool {
      if (!pub->reliable || pub->poll_fd < 0) {
        return false;
      }
      uint64_t junk = 0;
      return read(pub->poll_fd, &junk, sizeof(junk)) >= 0;
    };
    auto wake = [&]() { wake_subscribers(pub); };
    subspace::ops::PublishResult pr;
    if (pub->use_split_buffers) {
      subspace::ops::FlatMem payload_mem{
          static_cast<uint8_t*>(pub->payloads[buf_index]),
          pub->payload_sizes[buf_index]};
      pr = subspace::ops::activate_publisher_split(
          ccb_mem, buf_mem, payload_mem, buf_index,
          pub->buffer_slot_sizes[buf_index], pub->reliable, pub->checksum_size,
          pub->metadata_size, wait_slot, wake, pub->publisher_id,
          publisher_counters(pub), pub->prefix_size);
    } else {
      pr = subspace::ops::activate_publisher(
          ccb_mem, buf_mem, buf_index, pub->buffer_slot_sizes[buf_index],
          pub->reliable, pub->checksum_size, pub->metadata_size, wait_slot,
          wake, pub->publisher_id, publisher_counters(pub), pub->prefix_size);
    }
    if (!pr.ok) {
      set_err(pub->error, pr.error != nullptr ? pr.error : "activate failed");
      return false;
    }
    if (pr.retired_slot_id >= 0) {
      on_slot_retired_pub(pub, pr.retired_slot_id);
    }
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
  if (ccb->version != subspace::kChannelControlBlockVersion) {
    set_err(sub->error, "unexpected CCB version");
    return false;
  }
  if (sub->num_slots <= 0) {
    sub->num_slots = ccb->num_slots;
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
  if (!install_split_payloads(sub, /*is_publisher=*/false)) {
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
  if (!apply_get_buffers_to(client, pub)) {
    return false;
  }
  if (!map_all_buffers(pub)) {
    return false;
  }
  return install_split_payloads(pub, /*is_publisher=*/true);
}

extern "C" bool subspace_subscriber_refresh_buffers(SubspaceClient* client,
                                                    SubspaceSubscriber* sub) {
  if (client == nullptr || sub == nullptr || sub->channel_name[0] == '\0') {
    return false;
  }
  if (sub->ccb == nullptr && sub->ccb_fd >= 0) {
    if (!map_fd(sub->ccb_fd, &sub->ccb, &sub->ccb_size, sub->error)) {
      return false;
    }
  }
  if (!apply_get_buffers_to(client, sub)) {
    return false;
  }
  if (!map_all_buffers(sub)) {
    return false;
  }
  return install_split_payloads(sub, /*is_publisher=*/false);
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
  subspace::phaser::Request req;
  auto* cmd = req.mutable_resize_channel();
  cmd->set_channel_name(channel);
  cmd->set_new_slot_size(new_slot_size);
  subspace::phaser::Response resp;
  int fds[kMaxFds];
  long nfd = 0;
  if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, err)) {
    return false;
  }
  if (!resp.has_resize_channel()) {
    set_err(err, "unexpected response kind");
    return false;
  }
  const auto& rz = resp.resize_channel();
  if (!rz.error().empty()) {
    set_err(err, std::string(rz.error()).c_str());
    return false;
  }
  if (pub != nullptr) {
    pub->slot_size = rz.slot_size();
    if (rz.new_buffer_fd_index() >= 0) {
      int fd = fd_at(fds, static_cast<size_t>(nfd), rz.new_buffer_fd_index());
      int idx = rz.buffer_index();
      if (fd < 0 || idx < 0 || idx >= SUBSPACE_MAX_BUFFERS) {
        set_err(err, "bad resize buffer");
        return false;
      }
      pub->buffer_fds[idx] = fd;
      pub->buffers[idx] = nullptr;
      pub->buffer_sizes[idx] = 0;
      pub->buffer_slot_sizes[idx] = rz.slot_size();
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

bool ensure_publisher_slot_size(SubspacePublisher* pub, size_t len) {
  if (len <= static_cast<size_t>(pub->slot_size)) {
    return true;
  }
  if (pub->fixed_size) {
    set_err(pub->error, "message too large for fixed-size channel");
    return false;
  }
  if (pub->channel_name[0] == '\0') {
    set_err(pub->error, "cannot auto-resize without channel name");
    return false;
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
    return false;
  }
  subspace::phaser::Request req;
  auto* cmd = req.mutable_resize_channel();
  // char[] -> char* would pick PayloadBuffer::SetString's Str template.
  cmd->set_channel_name(std::string_view(pub->channel_name));
  cmd->set_new_slot_size(want);
  subspace::phaser::Response resp;
  int fds[kMaxFds];
  long nfd = 0;
  if (!call_rpc(req, &resp, fds, kMaxFds, &nfd, pub->error)) {
    return false;
  }
  if (!resp.has_resize_channel() || !resp.resize_channel().error().empty()) {
    set_err(pub->error,
            resp.has_resize_channel() && !resp.resize_channel().error().empty()
                ? std::string(resp.resize_channel().error()).c_str()
                : "resize failed");
    return false;
  }
  const auto& rz = resp.resize_channel();
  pub->slot_size = rz.slot_size();
  if (rz.new_buffer_fd_index() >= 0) {
    int fd = fd_at(fds, static_cast<size_t>(nfd), rz.new_buffer_fd_index());
    int idx = rz.buffer_index();
    if (fd < 0 || idx < 0 || idx >= SUBSPACE_MAX_BUFFERS) {
      set_err(pub->error, "bad resize buffer");
      return false;
    }
    pub->buffer_fds[idx] = fd;
    pub->buffers[idx] = nullptr;
    pub->buffer_sizes[idx] = 0;
    pub->buffer_slot_sizes[idx] = rz.slot_size();
    if (idx + 1 > pub->num_buffers) {
      pub->num_buffers = idx + 1;
    }
    if (!map_all_buffers(pub)) {
      return false;
    }
  }
  return true;
}

void clear_publisher_pending(SubspacePublisher* pub) {
  pub->pending_slot_id = -1;
  pub->pending_buffer_index = -1;
  pub->pending_buffer = nullptr;
  pub->pending_capacity = 0;
}

void on_slot_retired_pub(SubspacePublisher* pub, int slot_id) {
  notify_retirement_fds(pub->retirement_fds, pub->num_retirement_fds, slot_id);
}

void on_slot_retired_sub(SubspaceSubscriber* sub, int slot_id) {
  uint64_t one = 1;
  for (int i = 0; i < sub->num_pub_triggers; i++) {
    int fd = sub->pub_trigger_fds[i];
    if (fd >= 0) {
      (void)write(fd, &one, sizeof(one));
    }
  }
  notify_retirement_fds(sub->retirement_fds, sub->num_retirement_fds, slot_id);
}

extern "C" void subspace_cancel_publish(SubspacePublisher* pub) {
  if (pub == nullptr || pub->pending_slot_id < 0 || pub->ccb == nullptr) {
    if (pub != nullptr) {
      clear_publisher_pending(pub);
    }
    return;
  }
  subspace::ops::FlatMem ccb_mem{static_cast<uint8_t*>(pub->ccb),
                                 pub->ccb_size};
  subspace::ops::abandon_slot(ccb_mem, pub->pending_slot_id, pub->publisher_id);
  clear_publisher_pending(pub);
}

extern "C" bool subspace_get_message_buffer(SubspacePublisher* pub,
                                            size_t max_size,
                                            SubspacePublisherSlot* out) {
  if (pub == nullptr || out == nullptr) {
    return false;
  }
  std::memset(out, 0, sizeof(*out));
  out->slot_id = -1;
  out->buffer_index = -1;
  if (pub->num_leases > 0) {
    set_err(pub->error, "do not mix explicit leases with get_message_buffer");
    return false;
  }
  if (!subspace_publisher_map(pub)) {
    return false;
  }
  size_t need = max_size == 0 ? static_cast<size_t>(pub->slot_size) : max_size;
  if (pub->pending_slot_id >= 0) {
    if (need <= pub->pending_capacity && pub->pending_buffer != nullptr) {
      out->buffer = pub->pending_buffer;
      out->capacity = pub->pending_capacity;
      out->slot_id = pub->pending_slot_id;
      out->buffer_index = pub->pending_buffer_index;
      set_err(pub->error, "");
      return true;
    }
    subspace_cancel_publish(pub);
  }
  if (!ensure_publisher_slot_size(pub, need)) {
    return false;
  }
  if (pub->num_buffers < 1) {
    set_err(pub->error, "no buffers");
    return false;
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
  subspace::ops::ClaimResult cr;
  if (pub->use_split_buffers) {
    if (!install_split_payloads(pub, /*is_publisher=*/true)) {
      return false;
    }
    subspace::ops::FlatMem prefix_mem{static_cast<uint8_t*>(pub->buffers[buf_index]),
                                      pub->buffer_sizes[buf_index]};
    subspace::ops::FlatMem payload_mem{
        static_cast<uint8_t*>(pub->payloads[buf_index]),
        pub->payload_sizes[buf_index]};
    /* claim_slot_split picks a free slot; resolve payload after. */
    cr = subspace::ops::claim_slot_split(
        ccb_mem, prefix_mem, payload_mem, buf_index,
        pub->buffer_slot_sizes[buf_index], need, pub->reliable, wait_slot,
        nullptr, 0, pub->publisher_id, publisher_counters(pub),
        pub->prefix_size);
    if (cr.ok) {
      void* p = pub->split_slot_payloads != nullptr
                    ? pub->split_slot_payloads[split_slot_index(
                          buf_index, cr.slot_id)]
                    : nullptr;
      if (p == nullptr && pub->payloads[buf_index] != nullptr) {
        p = static_cast<uint8_t*>(pub->payloads[buf_index]) +
            subspace::SplitPayloadOffset(pub->buffer_slot_sizes[buf_index],
                                         cr.slot_id);
        if (pub->split_slot_payloads != nullptr) {
          pub->split_slot_payloads[split_slot_index(buf_index, cr.slot_id)] =
              p;
        }
      }
      cr.payload = p;
      cr.capacity = static_cast<size_t>(pub->buffer_slot_sizes[buf_index]);
    }
  } else {
    cr = subspace::ops::claim_slot(ccb_mem, buf_mem, buf_index,
                                   pub->buffer_slot_sizes[buf_index], need,
                                   pub->reliable, wait_slot, pub->publisher_id,
                                   publisher_counters(pub), pub->prefix_size);
  }
  if (!cr.ok) {
    set_err(pub->error, fail != nullptr ? fail : cr.error);
    return false;
  }
  if (cr.payload == nullptr) {
    subspace::ops::abandon_slot(ccb_mem, cr.slot_id, pub->publisher_id);
    set_err(pub->error, "payload not contiguous");
    return false;
  }
  pub->pending_slot_id = cr.slot_id;
  pub->pending_buffer_index = cr.buffer_index;
  pub->pending_buffer = cr.payload;
  pub->pending_capacity = cr.capacity;
  out->buffer = cr.payload;
  out->capacity = cr.capacity;
  out->slot_id = cr.slot_id;
  out->buffer_index = cr.buffer_index;
  set_err(pub->error, "");
  return true;
}

extern "C" uint64_t subspace_publish_message(SubspacePublisher* pub,
                                             size_t len) {
  if (pub == nullptr) {
    return 0;
  }
  if (pub->pending_slot_id < 0 || pub->pending_buffer == nullptr) {
    set_err(pub->error, "no pending message buffer");
    return 0;
  }
  if (len > pub->pending_capacity) {
    set_err(pub->error, "message too large for claimed slot");
    return 0;
  }
  if (pub->ccb == nullptr || pub->pending_buffer_index < 0 ||
      pub->pending_buffer_index >= pub->num_buffers) {
    set_err(pub->error, "bad pending buffer");
    return 0;
  }
  const int buf_index = pub->pending_buffer_index;
  subspace::ops::FlatMem ccb_mem{static_cast<uint8_t*>(pub->ccb),
                                 pub->ccb_size};
  subspace::ops::FlatMem buf_mem{static_cast<uint8_t*>(pub->buffers[buf_index]),
                                 pub->buffer_sizes[buf_index]};
  auto wake = [&]() { wake_subscribers(pub); };
  subspace::ops::PublishResult pr;
  if (pub->use_split_buffers) {
    pr = subspace::ops::commit_slot_split(
        ccb_mem, buf_mem, buf_index, pub->buffer_slot_sizes[buf_index],
        pub->pending_slot_id, len, pub->pending_buffer, pub->checksum_size,
        pub->metadata_size, wake, pub->publisher_id, /*is_activation=*/false,
        pub->prefix_size);
  } else {
    pr = subspace::ops::commit_slot(
        ccb_mem, buf_mem, buf_index, pub->buffer_slot_sizes[buf_index],
        pub->pending_slot_id, len, pub->pending_buffer, pub->checksum_size,
        pub->metadata_size, wake, pub->publisher_id, /*is_activation=*/false,
        pub->prefix_size);
  }
  clear_publisher_pending(pub);
  if (!pr.ok) {
    set_err(pub->error, pr.error);
    return 0;
  }
  if (pr.retired_slot_id >= 0) {
    on_slot_retired_pub(pub, pr.retired_slot_id);
  }
  set_err(pub->error, "");
  return pr.ordinal;
}

namespace {

SubspacePublisherBufferLease empty_lease() {
  SubspacePublisherBufferLease lease{};
  lease.buffer = nullptr;
  lease.buffer_size = 0;
  lease.slot_id = -1;
  lease.lease_id = 0;
  lease.buffer_index = -1;
  return lease;
}

int find_lease_index(const SubspacePublisher* pub, int32_t slot_id,
                     uint64_t lease_id) {
  if (pub == nullptr || lease_id == 0) {
    return -1;
  }
  for (int i = 0; i < pub->num_leases; i++) {
    if (pub->lease_slot_ids[i] == slot_id && pub->lease_ids[i] == lease_id) {
      return i;
    }
  }
  return -1;
}

uint64_t register_lease(SubspacePublisher* pub, int slot_id, int buffer_index,
                        void* buffer, size_t capacity) {
  if (pub->num_leases >= pub->max_outstanding_slot_leases ||
      pub->num_leases >= SUBSPACE_MAX_OUTSTANDING_LEASES) {
    return 0;
  }
  uint64_t id = pub->next_lease_id++;
  if (id == 0) {
    id = pub->next_lease_id++;
  }
  const int i = pub->num_leases++;
  pub->lease_ids[i] = id;
  pub->lease_slot_ids[i] = slot_id;
  pub->lease_buffer_indexes[i] = buffer_index;
  pub->lease_buffers[i] = buffer;
  pub->lease_capacities[i] = capacity;
  return id;
}

void remove_lease_at(SubspacePublisher* pub, int index) {
  if (pub == nullptr || index < 0 || index >= pub->num_leases) {
    return;
  }
  const int last = pub->num_leases - 1;
  if (index != last) {
    pub->lease_ids[index] = pub->lease_ids[last];
    pub->lease_slot_ids[index] = pub->lease_slot_ids[last];
    pub->lease_buffer_indexes[index] = pub->lease_buffer_indexes[last];
    pub->lease_buffers[index] = pub->lease_buffers[last];
    pub->lease_capacities[index] = pub->lease_capacities[last];
  }
  pub->lease_ids[last] = 0;
  pub->lease_slot_ids[last] = -1;
  pub->lease_buffer_indexes[last] = -1;
  pub->lease_buffers[last] = nullptr;
  pub->lease_capacities[last] = 0;
  pub->num_leases = last;
}

}  // namespace

extern "C" SubspacePublisherBufferLease subspace_acquire_publisher_buffer(
    SubspacePublisher* pub) {
  SubspacePublisherBufferLease lease = empty_lease();
  if (pub == nullptr) {
    return lease;
  }
  if (pub->pending_slot_id >= 0) {
    set_err(pub->error, "do not mix explicit leases with get_message_buffer");
    return lease;
  }
  if (pub->num_leases >= pub->max_outstanding_slot_leases) {
    set_err(pub->error, "");
    return lease; /* temporarily unavailable */
  }
  if (!subspace_publisher_map(pub)) {
    return lease;
  }
  size_t need = static_cast<size_t>(pub->slot_size);
  if (!ensure_publisher_slot_size(pub, need) || pub->num_buffers < 1) {
    return lease;
  }
  const int buf_index = pub->num_buffers - 1;
  subspace::ops::FlatMem ccb_mem{static_cast<uint8_t*>(pub->ccb),
                                 pub->ccb_size};
  subspace::ops::FlatMem buf_mem{static_cast<uint8_t*>(pub->buffers[buf_index]),
                                 pub->buffer_sizes[buf_index]};
  auto wait_slot = [&]() -> bool { return false; };
  subspace::ops::ClaimResult cr = subspace::ops::claim_slot(
      ccb_mem, buf_mem, buf_index, pub->buffer_slot_sizes[buf_index], need,
      pub->reliable, wait_slot, pub->publisher_id, publisher_counters(pub),
      pub->prefix_size);
  if (!cr.ok || cr.payload == nullptr) {
    if (cr.ok) {
      subspace::ops::abandon_slot(ccb_mem, cr.slot_id, pub->publisher_id);
    }
    set_err(pub->error, "");
    return lease;
  }
  uint64_t lid =
      register_lease(pub, cr.slot_id, cr.buffer_index, cr.payload, cr.capacity);
  if (lid == 0) {
    subspace::ops::abandon_slot(ccb_mem, cr.slot_id, pub->publisher_id);
    set_err(pub->error, "lease table full");
    return lease;
  }
  lease.buffer = cr.payload;
  lease.buffer_size = cr.capacity;
  lease.slot_id = cr.slot_id;
  lease.lease_id = lid;
  lease.buffer_index = cr.buffer_index;
  set_err(pub->error, "");
  return lease;
}

extern "C" SubspacePublisherBufferLease subspace_reclaim_publisher_buffer(
    SubspacePublisher* pub, int32_t slot_id) {
  SubspacePublisherBufferLease lease = empty_lease();
  if (pub == nullptr) {
    return lease;
  }
  if (pub->pending_slot_id >= 0) {
    set_err(pub->error, "do not mix explicit leases with get_message_buffer");
    return lease;
  }
  if (pub->num_leases >= pub->max_outstanding_slot_leases) {
    set_err(pub->error, "");
    return lease;
  }
  if (!subspace_publisher_map(pub) || pub->num_buffers < 1) {
    return lease;
  }
  size_t need = static_cast<size_t>(pub->slot_size);
  const int buf_index = pub->num_buffers - 1;
  subspace::ops::FlatMem ccb_mem{static_cast<uint8_t*>(pub->ccb),
                                 pub->ccb_size};
  subspace::ops::FlatMem buf_mem{static_cast<uint8_t*>(pub->buffers[buf_index]),
                                 pub->buffer_sizes[buf_index]};
  subspace::ops::ClaimResult cr = subspace::ops::claim_specific_slot(
      ccb_mem, buf_mem, buf_index, pub->buffer_slot_sizes[buf_index], slot_id,
      need, pub->reliable, pub->publisher_id);
  if (!cr.ok || cr.payload == nullptr) {
    if (cr.ok) {
      subspace::ops::abandon_slot(ccb_mem, cr.slot_id, pub->publisher_id);
    }
    set_err(pub->error, "");
    return lease;
  }
  uint64_t lid =
      register_lease(pub, cr.slot_id, cr.buffer_index, cr.payload, cr.capacity);
  if (lid == 0) {
    subspace::ops::abandon_slot(ccb_mem, cr.slot_id, pub->publisher_id);
    set_err(pub->error, "lease table full");
    return lease;
  }
  lease.buffer = cr.payload;
  lease.buffer_size = cr.capacity;
  lease.slot_id = cr.slot_id;
  lease.lease_id = lid;
  lease.buffer_index = cr.buffer_index;
  set_err(pub->error, "");
  return lease;
}

extern "C" uint64_t subspace_publish_publisher_buffer(
    SubspacePublisher* pub, SubspacePublisherBufferLease lease, size_t len) {
  if (pub == nullptr || lease.buffer == nullptr || lease.lease_id == 0) {
    if (pub != nullptr) {
      set_err(pub->error, "invalid lease");
    }
    return 0;
  }
  int idx = find_lease_index(pub, lease.slot_id, lease.lease_id);
  if (idx < 0) {
    set_err(pub->error, "stale lease");
    return 0;
  }
  if (len > pub->lease_capacities[idx]) {
    set_err(pub->error, "message too large for leased slot");
    return 0;
  }
  const int buf_index = pub->lease_buffer_indexes[idx];
  if (buf_index < 0 || buf_index >= pub->num_buffers) {
    set_err(pub->error, "bad lease buffer");
    return 0;
  }
  subspace::ops::FlatMem ccb_mem{static_cast<uint8_t*>(pub->ccb),
                                 pub->ccb_size};
  subspace::ops::FlatMem buf_mem{static_cast<uint8_t*>(pub->buffers[buf_index]),
                                 pub->buffer_sizes[buf_index]};
  auto wake = [&]() { wake_subscribers(pub); };
  subspace::ops::PublishResult pr = subspace::ops::commit_slot(
      ccb_mem, buf_mem, buf_index, pub->buffer_slot_sizes[buf_index],
      pub->lease_slot_ids[idx], len, pub->lease_buffers[idx],
      pub->checksum_size, pub->metadata_size, wake, pub->publisher_id,
      /*is_activation=*/false, pub->prefix_size);
  remove_lease_at(pub, idx);
  if (!pr.ok) {
    set_err(pub->error, pr.error);
    return 0;
  }
  if (pr.retired_slot_id >= 0) {
    on_slot_retired_pub(pub, pr.retired_slot_id);
  }
  set_err(pub->error, "");
  return pr.ordinal;
}

extern "C" bool subspace_release_publisher_buffer(
    SubspacePublisher* pub, SubspacePublisherBufferLease lease) {
  if (pub == nullptr || lease.lease_id == 0) {
    return false;
  }
  int idx = find_lease_index(pub, lease.slot_id, lease.lease_id);
  if (idx < 0) {
    set_err(pub->error, "stale lease");
    return false;
  }
  if (pub->ccb != nullptr) {
    subspace::ops::FlatMem ccb_mem{static_cast<uint8_t*>(pub->ccb),
                                   pub->ccb_size};
    subspace::ops::abandon_slot(ccb_mem, pub->lease_slot_ids[idx], pub->publisher_id);
  }
  remove_lease_at(pub, idx);
  set_err(pub->error, "");
  return true;
}

extern "C" uint64_t subspace_publish(SubspacePublisher* pub, const void* data,
                                     size_t len) {
  if (pub == nullptr || data == nullptr) {
    return 0;
  }
  /* Drop any unfinished zero-copy lease before the copy path claims. */
  subspace_cancel_publish(pub);
  if (!subspace_publisher_map(pub)) {
    return 0;
  }
  if (!ensure_publisher_slot_size(pub, len)) {
    return 0;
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
      pub->reliable, pub->checksum_size, pub->metadata_size, wait_slot, wake,
      pub->publisher_id, publisher_counters(pub), pub->prefix_size);
  if (!pr.ok) {
    set_err(pub->error, fail != nullptr ? fail : pr.error);
    return 0;
  }
  if (pr.retired_slot_id >= 0) {
    on_slot_retired_pub(pub, pr.retired_slot_id);
  }
  set_err(pub->error, "");
  return pr.ordinal;
}

bool refresh_subscriber_buffers(SubspaceSubscriber* sub) {
  if (sub->channel_name[0] == '\0') {
    return false;
  }
  if (!apply_get_buffers_to(nullptr, sub)) {
    return false;
  }
  if (!map_all_buffers(sub)) {
    return false;
  }
  return install_split_payloads(sub, /*is_publisher=*/false);
}

extern "C" bool subspace_release_message(SubspaceSubscriber* sub,
                                         const SubspaceMessage* msg) {
  if (sub == nullptr) {
    return false;
  }
  int slot_id = msg != nullptr ? msg->slot_id : sub->held_slot_id;
  if (slot_id < 0) {
    set_err(sub->error, "");
    return true;
  }
  if (sub->ccb == nullptr) {
    set_err(sub->error, "bad ccb");
    return false;
  }
  subspace::ops::FlatMem ccb_mem{static_cast<uint8_t*>(sub->ccb),
                                 sub->ccb_size};
  subspace::ops::ReleaseResult rel =
      subspace::ops::release_slot(ccb_mem, slot_id, sub->subscriber_id, sub->reliable);
  if (sub->held_slot_id == slot_id) {
    sub->held_slot_id = -1;
    sub->held_buffer_index = -1;
  }
  if (!rel.ok) {
    set_err(sub->error, rel.error);
    return false;
  }
  if (rel.retired) {
    on_slot_retired_sub(sub, rel.retired_slot_id);
  }
  set_err(sub->error, "");
  return true;
}

static bool read_subscriber_message(SubspaceSubscriber* sub,
                                    SubspaceMessage* out, bool wait,
                                    bool newest, bool keep_held = false) {
  if (sub == nullptr || out == nullptr) {
    return false;
  }
  std::memset(out, 0, sizeof(*out));
  out->slot_id = -1;
  out->buffer_index = -1;
  if (!keep_held && sub->held_slot_id >= 0) {
    SubspaceMessage held{};
    held.slot_id = sub->held_slot_id;
    (void)subspace_release_message(sub, &held);
  }
  if (!subspace_subscriber_map(sub)) {
    return false;
  }
  if (sub->subscriber_id < 0 ||
      sub->subscriber_id >= subspace::kDaveOsMaxSlotOwners) {
    set_err(sub->error, "bad subscriber id");
    return false;
  }

  auto* ccb = static_cast<subspace::ChannelControlBlock*>(sub->ccb);
  if (ccb != nullptr &&
      ccb->num_buffers.load(std::memory_order_acquire) > sub->num_buffers) {
    (void)refresh_subscriber_buffers(sub);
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
    auto* hdr = static_cast<subspace::ChannelControlBlock*>(sub->ccb);
    if (hdr != nullptr && hdr->num_buffers > sub->num_buffers) {
      (void)refresh_subscriber_buffers(sub);
    }
    return true;
  };

  subspace::ops::ReadOptions ropts;
  ropts.reliable = sub->reliable;
  ropts.verify_checksum = sub->verify_checksum;
  ropts.pass_checksum_errors = sub->pass_checksum_errors;
  ropts.pass_activation = sub->pass_activation;
  ropts.prefix_size = sub->prefix_size > 0
                          ? sub->prefix_size
                          : subspace::ChannelPrefixSize(sub->checksum_size,
                                                        sub->metadata_size);

  subspace::ops::TakenMessage t;
  if (sub->use_split_buffers) {
    (void)install_split_payloads(sub, /*is_publisher=*/false);
    auto pick_prefix = [&](int buf_index, subspace::ops::FlatMem* mem) -> bool {
      if (buf_index < 0 || buf_index >= sub->num_buffers || mem == nullptr ||
          sub->buffers[buf_index] == nullptr) {
        return false;
      }
      mem->base = static_cast<uint8_t*>(sub->buffers[buf_index]);
      mem->size = sub->buffer_sizes[buf_index];
      return true;
    };
    auto pick_payload = [&](int buf_index, int slot_id, size_t* capacity,
                            void** ptr) -> bool {
      if (buf_index < 0 || buf_index >= sub->num_buffers || ptr == nullptr ||
          capacity == nullptr || slot_id < 0 || slot_id >= sub->num_slots) {
        return false;
      }
      void* p = sub->split_slot_payloads != nullptr
                    ? sub->split_slot_payloads[split_slot_index(buf_index,
                                                                slot_id)]
                    : nullptr;
      if (p == nullptr && sub->payloads[buf_index] != nullptr) {
        p = static_cast<uint8_t*>(sub->payloads[buf_index]) +
            subspace::SplitPayloadOffset(sub->buffer_slot_sizes[buf_index],
                                         slot_id);
        if (sub->split_slot_payloads != nullptr) {
          sub->split_slot_payloads[split_slot_index(buf_index, slot_id)] = p;
        }
      }
      *ptr = p;
      *capacity = static_cast<size_t>(sub->buffer_slot_sizes[buf_index]);
      return p != nullptr || *capacity == 0;
    };
    if (newest) {
      t = subspace::ops::take_newest_split(ccb_mem, pick_prefix, pick_payload,
                                           sub->subscriber_id, ropts);
    } else {
      t = subspace::ops::take_next_split(ccb_mem, pick_prefix, pick_payload,
                                         sub->subscriber_id, wait_msg, ropts);
    }
  } else if (newest) {
    t = subspace::ops::take_newest(ccb_mem, pick, sub->subscriber_id, ropts);
    if ((!t.ok && t.slot_id < 0) && t.error != nullptr &&
        std::strcmp(t.error, "buffer not mapped") == 0) {
      if (refresh_subscriber_buffers(sub)) {
        t = subspace::ops::take_newest(ccb_mem, pick, sub->subscriber_id,
                                       ropts);
      }
    }
  } else {
    t = subspace::ops::take_next(ccb_mem, pick, sub->subscriber_id, wait_msg,
                                 ropts);
    if ((!t.ok && t.slot_id < 0) && t.error != nullptr &&
        std::strcmp(t.error, "buffer not mapped") == 0) {
      if (refresh_subscriber_buffers(sub)) {
        t = subspace::ops::take_next(ccb_mem, pick, sub->subscriber_id,
                                     []() { return false; }, ropts);
      }
    }
  }
  if (sub->reliable) {
    uint64_t one = 1;
    for (int i = 0; i < sub->num_pub_triggers; i++) {
      int fd = sub->pub_trigger_fds[i];
      if (fd >= 0) {
        (void)write(fd, &one, sizeof(one));
      }
    }
  }
  if (t.checksum_error && t.slot_id >= 0 && !sub->pass_checksum_errors) {
    (void)subspace::ops::release_slot(ccb_mem, t.slot_id, sub->subscriber_id, sub->reliable);
    set_err(sub->error, t.error);
    return false;
  }
  if (!t.ok) {
    if (t.slot_id >= 0) {
      subspace::ops::ReleaseResult rel =
          subspace::ops::release_slot(ccb_mem, t.slot_id, sub->subscriber_id, sub->reliable);
      if (rel.retired) {
        on_slot_retired_sub(sub, rel.retired_slot_id);
      }
    }
    set_err(sub->error, fail != nullptr ? fail : t.error);
    return false;
  }
  if (t.payload == nullptr && t.length > 0) {
    subspace::ops::ReleaseResult rel =
        subspace::ops::release_slot(ccb_mem, t.slot_id, sub->subscriber_id, sub->reliable);
    if (rel.retired) {
      on_slot_retired_sub(sub, rel.retired_slot_id);
    }
    set_err(sub->error, "payload not contiguous");
    return false;
  }
  if (!keep_held) {
    sub->held_slot_id = t.slot_id;
    sub->held_buffer_index = t.buffer_index;
  }
  out->buffer = t.payload;
  out->length = t.length;
  out->ordinal = t.ordinal;
  out->timestamp = t.timestamp;
  out->slot_id = t.slot_id;
  out->buffer_index = t.buffer_index;
  out->checksum_error = t.checksum_error;
  out->is_activation = t.is_activation;
  set_err(sub->error, "");
  return true;
}

extern "C" bool subspace_read_message(SubspaceSubscriber* sub,
                                      SubspaceMessage* out, bool wait) {
  return read_subscriber_message(sub, out, wait, /*newest=*/false);
}

extern "C" bool subspace_read_message_keep(SubspaceSubscriber* sub,
                                           SubspaceMessage* out, bool wait) {
  return read_subscriber_message(sub, out, wait, /*newest=*/false,
                                 /*keep_held=*/true);
}

extern "C" bool subspace_read_newest_message(SubspaceSubscriber* sub,
                                             SubspaceMessage* out) {
  return read_subscriber_message(sub, out, /*wait=*/false, /*newest=*/true);
}

extern "C" size_t subspace_read(SubspaceSubscriber* sub, void* out, size_t cap,
                                bool wait) {
  if (sub == nullptr || out == nullptr) {
    return 0;
  }
  SubspaceMessage msg{};
  if (!subspace_read_message(sub, &msg, wait)) {
    return 0;
  }
  size_t copy = msg.length > cap ? cap : msg.length;
  if (copy > 0 && msg.buffer != nullptr) {
    std::memcpy(out, msg.buffer, copy);
  }
  if (!subspace_release_message(sub, &msg)) {
    return 0;
  }
  return msg.length;
}

static subspace::MessagePrefix* prefix_at(void* buffers[], int num_buffers,
                                         int64_t buffer_slot_sizes[],
                                         int buf_index, int slot_id,
                                         int32_t prefix_size, bool split) {
  if (buffers == nullptr || buf_index < 0 || buf_index >= num_buffers ||
      slot_id < 0 || buffers[buf_index] == nullptr) {
    return nullptr;
  }
  uint8_t* base = static_cast<uint8_t*>(buffers[buf_index]);
  if (split) {
    return reinterpret_cast<subspace::MessagePrefix*>(
        base + subspace::SplitPrefixOffset(slot_id, prefix_size));
  }
  return reinterpret_cast<subspace::MessagePrefix*>(
      base + subspace::SlotStride(buffer_slot_sizes[buf_index], prefix_size) *
                 static_cast<size_t>(slot_id));
}

extern "C" void* subspace_publisher_metadata(SubspacePublisher* pub,
                                             size_t* size_out) {
  if (size_out != nullptr) {
    *size_out = 0;
  }
  if (pub == nullptr || pub->metadata_size <= 0 || pub->pending_slot_id < 0) {
    return nullptr;
  }
  if (!subspace_publisher_map(pub)) {
    return nullptr;
  }
  const int32_t prefix_size =
      pub->prefix_size > 0
          ? pub->prefix_size
          : subspace::ChannelPrefixSize(pub->checksum_size, pub->metadata_size);
  subspace::MessagePrefix* prefix = prefix_at(
      pub->buffers, pub->num_buffers, pub->buffer_slot_sizes,
      pub->pending_buffer_index, pub->pending_slot_id, prefix_size,
      pub->use_split_buffers);
  if (prefix == nullptr) {
    return nullptr;
  }
  if (size_out != nullptr) {
    *size_out = static_cast<size_t>(pub->metadata_size);
  }
  return subspace::PrefixMetadata(prefix, pub->checksum_size);
}

extern "C" const void* subspace_subscriber_metadata(SubspaceSubscriber* sub,
                                                    size_t* size_out) {
  if (size_out != nullptr) {
    *size_out = 0;
  }
  if (sub == nullptr || sub->metadata_size <= 0 || sub->held_slot_id < 0) {
    return nullptr;
  }
  if (!subspace_subscriber_map(sub)) {
    return nullptr;
  }
  const int32_t prefix_size =
      sub->prefix_size > 0
          ? sub->prefix_size
          : subspace::ChannelPrefixSize(sub->checksum_size, sub->metadata_size);
  const subspace::MessagePrefix* prefix = prefix_at(
      sub->buffers, sub->num_buffers, sub->buffer_slot_sizes,
      sub->held_buffer_index, sub->held_slot_id, prefix_size,
      sub->use_split_buffers);
  if (prefix == nullptr) {
    return nullptr;
  }
  if (size_out != nullptr) {
    *size_out = static_cast<size_t>(sub->metadata_size);
  }
  return subspace::PrefixMetadata(prefix, sub->checksum_size);
}
