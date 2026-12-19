#include "client.h"

#include <cstdint>
#include <cstring>
#include <new>
#include <utility>

#include <syscall.h>
#include <sys/pidfd.h>
#include <unistd.h>

namespace subspace {
namespace {

Status ErrFrom(const char* fallback, const char* detail) {
  if (detail != nullptr && detail[0] != '\0') {
    return Status::Error(detail);
  }
  return Status::Error(fallback != nullptr ? fallback : "error");
}

Status WaitOnFd(int fd, int interrupt_fd, std::chrono::nanoseconds timeout,
                int* which) {
  if (which != nullptr) {
    *which = -1;
  }
  if (fd < 0) {
    return Status::Error("no poll fd");
  }
  struct pollfd fds[2];
  nfds_t n = 1;
  fds[0].fd = fd;
  fds[0].events = POLLIN;
  fds[0].revents = 0;
  if (interrupt_fd >= 0) {
    fds[1].fd = interrupt_fd;
    fds[1].events = POLLIN;
    fds[1].revents = 0;
    n = 2;
  }
  int rc = ::poll(fds, n, co20::TimeoutMs(timeout));
  if (rc < 0) {
    return Status::Error("poll failed");
  }
  if (rc == 0) {
    return Status::Error("timeout");
  }
  if (fds[0].revents & (POLLIN | POLLERR | POLLHUP)) {
    uint64_t junk = 0;
    (void)::read(fd, &junk, sizeof(junk));
    if (which != nullptr) {
      *which = fd;
    }
    return Status::Ok();
  }
  if (n == 2 && (fds[1].revents & (POLLIN | POLLERR | POLLHUP))) {
    if (which != nullptr) {
      *which = interrupt_fd;
    }
    return Status::Ok();
  }
  return Status::Error("poll: no events");
}

co20::StatusTask WaitAsyncOnFd(int fd, std::chrono::nanoseconds timeout) {
  if (fd < 0) {
    co_return Status::Error("no poll fd");
  }
  int rc = co_await co20::PollAwaiter{fd, co20::TimeoutMs(timeout)};
  if (rc < 0) {
    co_return Status::Error("poll failed");
  }
  if (rc == 0) {
    co_return Status::Error("timeout");
  }
  uint64_t junk = 0;
  (void)::read(fd, &junk, sizeof(junk));
  co_return Status::Ok();
}

int32_t EffectiveChecksumSize(const PublisherOptions& opts) {
  if (!opts.checksum) {
    return 0;
  }
  return opts.checksum_size > 0 ? opts.checksum_size : 4;
}

}  // namespace

Message::~Message() { Reset(); }

Message::Message(Message&& o) noexcept
    : length(o.length),
      buffer(o.buffer),
      ordinal(o.ordinal),
      timestamp(o.timestamp),
      slot_id(o.slot_id),
      buffer_index(o.buffer_index),
      checksum_error(o.checksum_error),
      owner_(o.owner_),
      owned_(o.owned_) {
  o.owned_ = false;
  o.owner_ = nullptr;
  o.buffer = nullptr;
  o.length = 0;
  o.slot_id = -1;
}

Message& Message::operator=(Message&& o) noexcept {
  if (this != &o) {
    Reset();
    length = o.length;
    buffer = o.buffer;
    ordinal = o.ordinal;
    timestamp = o.timestamp;
    slot_id = o.slot_id;
    buffer_index = o.buffer_index;
    checksum_error = o.checksum_error;
    owner_ = o.owner_;
    owned_ = o.owned_;
    o.owned_ = false;
    o.owner_ = nullptr;
    o.buffer = nullptr;
    o.length = 0;
    o.slot_id = -1;
  }
  return *this;
}

void Message::Reset() {
  /* Only release if this Message still owns the subscriber's held slot.
   * A later ReadMessage auto-releases via the C API, which advances
   * held_slot_id — the old Message must not decrement refs again. */
  if (owned_ && owner_ != nullptr && slot_id >= 0 &&
      owner_->raw_.held_slot_id == slot_id) {
    owner_->ReleaseHeld(slot_id);
  }
  owned_ = false;
  owner_ = nullptr;
  buffer = nullptr;
  length = 0;
  slot_id = -1;
}

ClientImpl::~ClientImpl() {
  if (inited_) {
    (void)subspace_client_close(&client_);
    inited_ = false;
  }
}

Status ClientImpl::Init(const std::string& client_name) {
  if (inited_) {
    return Status::Ok();
  }
  name_ = client_name.empty() ? "daveos" : client_name;
  if (!subspace_client_init(&client_, name_.c_str())) {
    return ErrFrom("client init failed", client_.error);
  }
  inited_ = true;
  return Status::Ok();
}

StatusOr<Publisher> ClientImpl::CreatePublisher(
    const std::string& channel_name, const PublisherOptions& opts) {
  if (!inited_) {
    return Status::Error("client not initialized");
  }
  if (opts.slot_size <= 0 || opts.num_slots <= 0) {
    return Status::Error("slot_size and num_slots required");
  }
  return CreatePublisher(channel_name, opts.slot_size, opts.num_slots, opts);
}

StatusOr<Publisher> ClientImpl::CreatePublisher(
    const std::string& channel_name, SlotSizeType slot_size, int num_slots,
    const PublisherOptions& opts) {
  if (!inited_) {
    return Status::Error("client not initialized");
  }
  SubspacePublisherOptions copts{};
  copts.num_slots = num_slots > 0 ? num_slots : opts.num_slots;
  copts.slot_size = slot_size > 0 ? slot_size : opts.slot_size;
  copts.reliable = opts.reliable;
  copts.fixed_size = opts.fixed_size;
  copts.max_slot_size = opts.max_slot_size;
  copts.notify_retirement = opts.notify_retirement;
  copts.checksum_size = EffectiveChecksumSize(opts);
  copts.metadata_size = opts.metadata_size;
  copts.max_outstanding_slot_leases =
      opts.max_outstanding_slot_leases > 0 ? opts.max_outstanding_slot_leases
                                           : 1;
  copts.use_split_buffers = opts.use_split_buffers;
  copts.activate = opts.activate;
  /* C++ SplitBufferCallbacks are installed via the C options when present;
   * heap/DMA demos use the C API callbacks directly. */

  SubspacePublisher raw{};
  if (!subspace_create_publisher_opts(&client_, channel_name.c_str(), &copts,
                                      &raw)) {
    return ErrFrom("create publisher failed", raw.error);
  }
  if (!subspace_publisher_map(&raw)) {
    char err[SUBSPACE_MAX_ERROR]{};
    (void)subspace_remove_publisher(&client_, channel_name.c_str(),
                                    raw.publisher_id, err);
    Status st = ErrFrom("publisher map failed", raw.error);
    subspace_publisher_close(&raw);
    return st;
  }
  /* Subscriber trigger fds are refreshed lazily before publish. */
  return Publisher(shared_from_this(), raw);
}

StatusOr<Subscriber> ClientImpl::CreateSubscriber(
    const std::string& channel_name, const SubscriberOptions& opts) {
  if (!inited_) {
    return Status::Error("client not initialized");
  }
  SubspaceSubscriber raw{};
  SubspaceSubscriberOptions copts{};
  copts.reliable = opts.reliable;
  copts.checksum = opts.checksum;
  copts.pass_checksum_errors = opts.pass_checksum_errors;
  copts.pass_activation = opts.pass_activation;
  if (!subspace_create_subscriber_opts(&client_, channel_name.c_str(), &copts,
                                      &raw)) {
    return ErrFrom("create subscriber failed", raw.error);
  }
  if (!subspace_subscriber_map(&raw)) {
    char err[SUBSPACE_MAX_ERROR]{};
    (void)subspace_remove_subscriber(&client_, channel_name.c_str(),
                                     raw.subscriber_id, err);
    Status st = ErrFrom("subscriber map failed", raw.error);
    subspace_subscriber_close(&raw);
    return st;
  }
  return Subscriber(shared_from_this(), raw, opts);
}

StatusOr<ChannelInfo> ClientImpl::GetChannelInfo(
    const std::string& channel_name) {
  if (!inited_) {
    return Status::Error("client not initialized");
  }
  char err[SUBSPACE_MAX_ERROR]{};
  int pubs = 0;
  int subs = 0;
  if (!subspace_channel_info(&client_, channel_name.c_str(), &pubs, &subs,
                             err)) {
    return ErrFrom("channel_info failed", err);
  }
  ChannelInfo info;
  info.channel_name = channel_name;
  info.num_publishers = pubs;
  info.num_subscribers = subs;
  return info;
}

Publisher::Publisher(std::shared_ptr<ClientImpl> client, SubspacePublisher raw)
    : client_(std::move(client)), raw_(raw), open_(true) {}

Publisher::~Publisher() {
  if (open_ && client_) {
    CancelPublish();
    char err[SUBSPACE_MAX_ERROR]{};
    (void)subspace_remove_publisher(client_->c_client(), raw_.channel_name,
                                    raw_.publisher_id, err);
    subspace_publisher_close(&raw_);
    open_ = false;
  }
}

Publisher::Publisher(Publisher&& o) noexcept
    : client_(std::move(o.client_)), raw_(o.raw_), open_(o.open_) {
  o.open_ = false;
  o.raw_.split_slot_payloads = nullptr;
  o.raw_.split_slot_handles = nullptr;
  o.raw_.split_slot_private = nullptr;
}

Publisher& Publisher::operator=(Publisher&& o) noexcept {
  if (this != &o) {
    if (open_ && client_) {
      CancelPublish();
      char err[SUBSPACE_MAX_ERROR]{};
      (void)subspace_remove_publisher(client_->c_client(), raw_.channel_name,
                                      raw_.publisher_id, err);
      subspace_publisher_close(&raw_);
    }
    client_ = std::move(o.client_);
    raw_ = o.raw_;
    open_ = o.open_;
    o.open_ = false;
    o.raw_.split_slot_payloads = nullptr;
    o.raw_.split_slot_handles = nullptr;
    o.raw_.split_slot_private = nullptr;
  }
  return *this;
}

Status Publisher::RefreshTriggers() {
  if (!open_ || !client_) {
    return Status::Error("publisher closed");
  }
  char err[SUBSPACE_MAX_ERROR]{};
  if (!subspace_get_triggers(client_->c_client(), raw_.channel_name, &raw_,
                             err)) {
    return ErrFrom("get_triggers failed", err);
  }
  return Status::Ok();
}

StatusOr<void*> Publisher::GetMessageBuffer(SlotSizeType max_size) {
  if (!open_) {
    return Status::Error("publisher closed");
  }
  if (auto st = RefreshTriggers(); !st) {
    return st;
  }
  size_t need = 0;
  if (max_size < 0) {
    need = 0; /* C API: 0 => full slot */
  } else {
    need = static_cast<size_t>(max_size);
  }
  SubspacePublisherSlot slot{};
  if (!subspace_get_message_buffer(&raw_, need, &slot) ||
      slot.buffer == nullptr) {
    return ErrFrom("GetMessageBuffer failed", raw_.error);
  }
  return slot.buffer;
}

StatusOr<std::span<std::byte>> Publisher::GetMessageBufferSpan(
    SlotSizeType max_size) {
  auto buf = GetMessageBuffer(max_size);
  if (!buf) {
    return buf.status();
  }
  size_t cap = raw_.pending_capacity;
  return std::span<std::byte>(static_cast<std::byte*>(*buf), cap);
}

StatusOr<Message> Publisher::PublishMessage(int64_t message_size) {
  if (!open_) {
    return Status::Error("publisher closed");
  }
  if (message_size < 0) {
    return Status::Error("negative message size");
  }
  uint64_t ord =
      subspace_publish_message(&raw_, static_cast<size_t>(message_size));
  if (ord == 0) {
    return ErrFrom("PublishMessage failed", raw_.error);
  }
  Message m;
  m.ordinal = ord;
  m.length = static_cast<size_t>(message_size);
  m.buffer = nullptr; /* published; no longer writable */
  return m;
}

StatusOr<uint64_t> Publisher::WriteFds(std::span<const int> fds) {
  if (!open_) {
    return Status::Error("publisher closed");
  }
  if (raw_.slot_size < 0) {
    return Status::Error("bad slot size");
  }
  /* Payload is [sender tid][count][fd...], all ints. */
  constexpr size_t kHeaderInts = 2;
  const size_t slot_ints = static_cast<size_t>(raw_.slot_size) / sizeof(int);
  if (slot_ints < kHeaderInts || fds.size() > slot_ints - kHeaderInts ||
      fds.size() > static_cast<size_t>(INT32_MAX)) {
    return Status::Error("too many file descriptors for the slot");
  }
  const long tid = ::syscall(SYS_gettid);
  if (tid <= 0 || tid > INT32_MAX) {
    return Status::Error("gettid failed");
  }

  const size_t nbytes = (kHeaderInts + fds.size()) * sizeof(int);
  auto buf = GetMessageBuffer(static_cast<SlotSizeType>(nbytes));
  if (!buf) {
    return buf.status();
  }
  auto* words = static_cast<int*>(*buf);
  words[0] = static_cast<int>(tid);
  words[1] = static_cast<int>(fds.size());
  if (!fds.empty()) {
    std::memcpy(words + 2, fds.data(), fds.size() * sizeof(int));
  }
  auto published = PublishMessage(static_cast<int64_t>(nbytes));
  if (!published) {
    return published.status();
  }
  return published->ordinal;
}

void Publisher::CancelPublish() {
  if (open_) {
    subspace_cancel_publish(&raw_);
  }
}

StatusOr<PublisherBufferLease> Publisher::AcquireBufferLease() {
  if (!open_) {
    return Status::Error("publisher closed");
  }
  if (auto st = RefreshTriggers(); !st) {
    return st;
  }
  SubspacePublisherBufferLease raw =
      subspace_acquire_publisher_buffer(&raw_);
  if (raw.buffer == nullptr) {
    if (raw_.error[0] != '\0') {
      return ErrFrom("AcquireBufferLease failed", raw_.error);
    }
    return PublisherBufferLease{}; /* unavailable */
  }
  PublisherBufferLease lease;
  lease.buffer = raw.buffer;
  lease.buffer_size = raw.buffer_size;
  lease.slot_id = raw.slot_id;
  lease.lease_id = raw.lease_id;
  lease.buffer_index = raw.buffer_index;
  return lease;
}

StatusOr<PublisherBufferLease> Publisher::ReclaimBufferLease(int32_t slot_id) {
  if (!open_) {
    return Status::Error("publisher closed");
  }
  if (auto st = RefreshTriggers(); !st) {
    return st;
  }
  SubspacePublisherBufferLease raw =
      subspace_reclaim_publisher_buffer(&raw_, slot_id);
  if (raw.buffer == nullptr) {
    if (raw_.error[0] != '\0') {
      return ErrFrom("ReclaimBufferLease failed", raw_.error);
    }
    return PublisherBufferLease{};
  }
  PublisherBufferLease lease;
  lease.buffer = raw.buffer;
  lease.buffer_size = raw.buffer_size;
  lease.slot_id = raw.slot_id;
  lease.lease_id = raw.lease_id;
  lease.buffer_index = raw.buffer_index;
  return lease;
}

StatusOr<ScopedPublisherBufferLease> Publisher::AcquireScopedBufferLease() {
  auto lease_or = AcquireBufferLease();
  if (!lease_or) {
    return lease_or.status();
  }
  return ScopedPublisherBufferLease(this, *std::move(lease_or));
}

StatusOr<ScopedPublisherBufferLease> Publisher::ReclaimScopedBufferLease(
    int32_t slot_id) {
  auto lease_or = ReclaimBufferLease(slot_id);
  if (!lease_or) {
    return lease_or.status();
  }
  return ScopedPublisherBufferLease(this, *std::move(lease_or));
}

StatusOr<Message> Publisher::PublishBufferLease(
    const PublisherBufferLease& lease, int64_t message_size) {
  if (!open_) {
    return Status::Error("publisher closed");
  }
  if (message_size < 0) {
    return Status::Error("negative message size");
  }
  SubspacePublisherBufferLease raw{};
  raw.buffer = lease.buffer;
  raw.buffer_size = lease.buffer_size;
  raw.slot_id = lease.slot_id;
  raw.lease_id = lease.lease_id;
  raw.buffer_index = lease.buffer_index;
  uint64_t ord = subspace_publish_publisher_buffer(
      &raw_, raw, static_cast<size_t>(message_size));
  if (ord == 0) {
    return ErrFrom("PublishBufferLease failed", raw_.error);
  }
  Message m;
  m.ordinal = ord;
  m.length = static_cast<size_t>(message_size);
  m.slot_id = lease.slot_id;
  return m;
}

Status Publisher::ReleaseBufferLease(const PublisherBufferLease& lease) {
  if (!open_) {
    return Status::Error("publisher closed");
  }
  SubspacePublisherBufferLease raw{};
  raw.buffer = lease.buffer;
  raw.buffer_size = lease.buffer_size;
  raw.slot_id = lease.slot_id;
  raw.lease_id = lease.lease_id;
  raw.buffer_index = lease.buffer_index;
  if (!subspace_release_publisher_buffer(&raw_, raw)) {
    return ErrFrom("ReleaseBufferLease failed", raw_.error);
  }
  return Status::Ok();
}

ScopedPublisherBufferLease::ScopedPublisherBufferLease(Publisher* owner,
                                                       PublisherBufferLease lease)
    : owner_(owner), lease_(lease) {}

ScopedPublisherBufferLease::~ScopedPublisherBufferLease() {
  if (owner_ != nullptr && lease_.buffer != nullptr) {
    (void)owner_->ReleaseBufferLease(lease_);
  }
}

ScopedPublisherBufferLease::ScopedPublisherBufferLease(
    ScopedPublisherBufferLease&& o) noexcept
    : owner_(o.owner_), lease_(o.lease_) {
  o.Invalidate();
}

ScopedPublisherBufferLease& ScopedPublisherBufferLease::operator=(
    ScopedPublisherBufferLease&& o) noexcept {
  if (this != &o) {
    if (owner_ != nullptr && lease_.buffer != nullptr) {
      (void)owner_->ReleaseBufferLease(lease_);
    }
    owner_ = o.owner_;
    lease_ = o.lease_;
    o.Invalidate();
  }
  return *this;
}

void ScopedPublisherBufferLease::Invalidate() {
  owner_ = nullptr;
  lease_ = PublisherBufferLease{};
}

StatusOr<Message> ScopedPublisherBufferLease::Publish(int64_t message_size) {
  if (owner_ == nullptr || lease_.buffer == nullptr) {
    return Status::Error("lease inactive");
  }
  auto msg = owner_->PublishBufferLease(lease_, message_size);
  Invalidate();
  return msg;
}

Status ScopedPublisherBufferLease::Release() {
  if (owner_ == nullptr || lease_.buffer == nullptr) {
    return Status::Ok();
  }
  Status st = owner_->ReleaseBufferLease(lease_);
  Invalidate();
  return st;
}

Status Publisher::Wait() {
  return Wait(std::chrono::nanoseconds(0));
}

Status Publisher::Wait(std::chrono::nanoseconds timeout) {
  if (!open_) {
    return Status::Error("publisher closed");
  }
  return WaitOnFd(raw_.poll_fd, -1, timeout, nullptr);
}

StatusOr<int> Publisher::Wait(int interrupt_fd) {
  return Wait(interrupt_fd, std::chrono::nanoseconds(0));
}

StatusOr<int> Publisher::Wait(int interrupt_fd,
                              std::chrono::nanoseconds timeout) {
  if (!open_) {
    return Status::Error("publisher closed");
  }
  int which = -1;
  Status st = WaitOnFd(raw_.poll_fd, interrupt_fd, timeout, &which);
  if (!st) {
    return st;
  }
  return which;
}

co20::StatusTask Publisher::WaitAsync() {
  return WaitAsync(std::chrono::nanoseconds(0));
}

co20::StatusTask Publisher::WaitAsync(std::chrono::nanoseconds timeout) {
  if (!open_) {
    co_return Status::Error("publisher closed");
  }
  co_return co_await WaitAsyncOnFd(raw_.poll_fd, timeout);
}

pollfd Publisher::GetPollFd() const {
  struct pollfd p;
  p.fd = raw_.poll_fd;
  p.events = POLLIN;
  p.revents = 0;
  return p;
}
int Publisher::GetFileDescriptor() const { return raw_.poll_fd; }
int Publisher::GetRetirementFd() const { return raw_.retirement_fd; }
std::string Publisher::Name() const { return raw_.channel_name; }
bool Publisher::IsReliable() const { return raw_.reliable; }
bool Publisher::IsFixedSize() const { return raw_.fixed_size; }
SlotSizeType Publisher::SlotSize() const { return raw_.slot_size; }
int32_t Publisher::NumSlots() const { return raw_.num_slots; }
int32_t Publisher::ChecksumSize() const { return raw_.checksum_size; }
int32_t Publisher::MetadataSize() const { return raw_.metadata_size; }

std::span<std::byte> Publisher::GetMetadata() {
  size_t n = 0;
  void* p = subspace_publisher_metadata(&raw_, &n);
  if (p == nullptr || n == 0) {
    return {};
  }
  return std::span<std::byte>(static_cast<std::byte*>(p), n);
}

Subscriber::Subscriber(std::shared_ptr<ClientImpl> client,
                       SubspaceSubscriber raw, SubscriberOptions opts)
    : client_(std::move(client)),
      raw_(raw),
      opts_(std::move(opts)),
      open_(true) {}

Subscriber::~Subscriber() {
  if (open_ && client_) {
    ClearActiveMessage();
    char err[SUBSPACE_MAX_ERROR]{};
    (void)subspace_remove_subscriber(client_->c_client(), raw_.channel_name,
                                     raw_.subscriber_id, err);
    subspace_subscriber_close(&raw_);
    open_ = false;
  }
}

Subscriber::Subscriber(Subscriber&& o) noexcept
    : client_(std::move(o.client_)),
      raw_(o.raw_),
      opts_(std::move(o.opts_)),
      open_(o.open_) {
  o.open_ = false;
  o.raw_.split_slot_payloads = nullptr;
  o.raw_.split_slot_handles = nullptr;
  o.raw_.split_slot_private = nullptr;
}

Subscriber& Subscriber::operator=(Subscriber&& o) noexcept {
  if (this != &o) {
    if (open_ && client_) {
      ClearActiveMessage();
      char err[SUBSPACE_MAX_ERROR]{};
      (void)subspace_remove_subscriber(client_->c_client(), raw_.channel_name,
                                       raw_.subscriber_id, err);
      subspace_subscriber_close(&raw_);
    }
    client_ = std::move(o.client_);
    raw_ = o.raw_;
    opts_ = std::move(o.opts_);
    open_ = o.open_;
    o.open_ = false;
    o.raw_.split_slot_payloads = nullptr;
    o.raw_.split_slot_handles = nullptr;
    o.raw_.split_slot_private = nullptr;
  }
  return *this;
}

void Subscriber::ReleaseHeld(int slot_id) {
  if (slot_id < 0) {
    return;
  }
  SubspaceMessage msg{};
  msg.slot_id = slot_id;
  (void)subspace_release_message(&raw_, &msg);
}

void Subscriber::ClearActiveMessage() {
  if (!open_) {
    return;
  }
  if (raw_.held_slot_id >= 0) {
    ReleaseHeld(raw_.held_slot_id);
  }
}

StatusOr<Message> Subscriber::ReadMessage(ReadMode mode,
                                          ClearTrigger clear_trigger) {
  if (!open_) {
    return Status::Error("subscriber closed");
  }
  const bool wait = false;
  if (clear_trigger == ClearTrigger::kClearTrigger && raw_.poll_fd >= 0) {
    /* Non-blocking drain of the trigger so a subsequent Wait blocks. */
    struct pollfd p;
    p.fd = raw_.poll_fd;
    p.events = POLLIN;
    p.revents = 0;
    if (::poll(&p, 1, 0) > 0) {
      uint64_t junk = 0;
      (void)::read(raw_.poll_fd, &junk, sizeof(junk));
    }
  }

  SubspaceMessage raw_msg{};
  const bool got = mode == ReadMode::kReadNewest
                       ? subspace_read_newest_message(&raw_, &raw_msg)
                       : subspace_read_message(&raw_, &raw_msg, wait);
  if (!got) {
    if (raw_.error[0] != '\0' &&
        (std::strcmp(raw_.error, "no message") == 0 ||
         std::strcmp(raw_.error, "no poll fd") == 0)) {
      Message empty;
      return empty;
    }
    if (opts_.pass_checksum_errors &&
        std::strstr(raw_.error, "checksum") != nullptr) {
      Message m;
      m.checksum_error = true;
      return m;
    }
    return ErrFrom("ReadMessage failed", raw_.error);
  }

  Message m;
  m.length = raw_msg.length;
  m.buffer = raw_msg.buffer;
  m.ordinal = raw_msg.ordinal;
  m.timestamp = raw_msg.timestamp;
  m.slot_id = raw_msg.slot_id;
  m.buffer_index = raw_msg.buffer_index;
  m.checksum_error = raw_msg.checksum_error;
  m.owner_ = this;
  m.owned_ = true;
  return m;
}

StatusOr<size_t> Subscriber::ReadFds(std::span<int> fds) {
  return read_fds(fds.empty() ? nullptr : fds.data(), fds.size_bytes());
}

StatusOr<size_t> Subscriber::read_fds(void* buf, size_t max_bytes) {
  if (!open_) {
    return Status::Error("subscriber closed");
  }
  SubspaceMessage raw_msg{};
  if (!subspace_read_message(&raw_, &raw_msg, true)) {
    return ErrFrom("read_fds failed", raw_.error);
  }
  auto release = [&]() {
    (void)subspace_release_message(&raw_, &raw_msg);
  };
  if (raw_msg.buffer == nullptr || raw_msg.length < 2 * sizeof(int) ||
      raw_msg.length % sizeof(int) != 0) {
    release();
    return Status::Error("file descriptor message is truncated");
  }
  const auto* words = static_cast<const int*>(raw_msg.buffer);
  const int sender = words[0];
  const int count = words[1];
  if (sender <= 0 || count < 0) {
    release();
    return Status::Error("missing sender pid");
  }
  const size_t n = static_cast<size_t>(count);
  if (raw_msg.length != (2 + n) * sizeof(int)) {
    release();
    return Status::Error("file descriptor message is truncated");
  }
  const size_t need = n * sizeof(int);
  if (need > max_bytes || (need > 0 && buf == nullptr)) {
    release();
    return Status::Error("insufficient buffer for file descriptors");
  }
  if (n == 0) {
    release();
    return static_cast<size_t>(0);
  }
  const auto* src = words + 2;
  auto* dst = static_cast<int*>(buf);
  int* local = new (std::nothrow) int[n];
  if (local == nullptr) {
    release();
    return Status::Error("out of memory");
  }
  std::memcpy(local, src, need);
  int pidfd = ::pidfd_open(static_cast<int>(sender), 0);
  if (pidfd < 0) {
    delete[] local;
    release();
    return Status::Error("pidfd_open failed");
  }
  if (::pidfd_getfds(pidfd, local, n, 0) != 0) {
    delete[] local;
    (void)::close(pidfd);
    release();
    return Status::Error("pidfd_getfds failed");
  }
  std::memcpy(dst, local, need);
  delete[] local;
  (void)::close(pidfd);
  release();
  return need;
}

void Subscriber::ReleaseMessage(const Message& msg) {
  if (msg.slot_id >= 0) {
    ReleaseHeld(msg.slot_id);
  }
}

Status Subscriber::Wait() { return Wait(std::chrono::nanoseconds(0)); }

Status Subscriber::Wait(std::chrono::nanoseconds timeout) {
  if (!open_) {
    return Status::Error("subscriber closed");
  }
  return WaitOnFd(raw_.poll_fd, -1, timeout, nullptr);
}

StatusOr<int> Subscriber::Wait(int interrupt_fd) {
  return Wait(interrupt_fd, std::chrono::nanoseconds(0));
}

StatusOr<int> Subscriber::Wait(int interrupt_fd,
                               std::chrono::nanoseconds timeout) {
  if (!open_) {
    return Status::Error("subscriber closed");
  }
  int which = -1;
  Status st = WaitOnFd(raw_.poll_fd, interrupt_fd, timeout, &which);
  if (!st) {
    return st;
  }
  return which;
}

co20::StatusTask Subscriber::WaitAsync() {
  return WaitAsync(std::chrono::nanoseconds(0));
}

co20::StatusTask Subscriber::WaitAsync(std::chrono::nanoseconds timeout) {
  if (!open_) {
    co_return Status::Error("subscriber closed");
  }
  co_return co_await WaitAsyncOnFd(raw_.poll_fd, timeout);
}

pollfd Subscriber::GetPollFd() const {
  struct pollfd p;
  p.fd = raw_.poll_fd;
  p.events = POLLIN;
  p.revents = 0;
  return p;
}
int Subscriber::GetFileDescriptor() const { return raw_.poll_fd; }
std::string Subscriber::Name() const { return raw_.channel_name; }
bool Subscriber::IsReliable() const { return raw_.reliable; }
SlotSizeType Subscriber::SlotSize() const { return raw_.slot_size; }
int32_t Subscriber::NumSlots() const { return raw_.num_slots; }
int32_t Subscriber::ChecksumSize() const { return raw_.checksum_size; }
int32_t Subscriber::MetadataSize() const { return raw_.metadata_size; }

std::span<const std::byte> Subscriber::GetMetadata() {
  size_t n = 0;
  const void* p = subspace_subscriber_metadata(&raw_, &n);
  if (p == nullptr || n == 0) {
    return {};
  }
  return std::span<const std::byte>(static_cast<const std::byte*>(p), n);
}

}  // namespace subspace
