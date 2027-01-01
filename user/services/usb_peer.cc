#include "usb_peer.h"

#include "subspace.h"
#include "usb_peer_abi.h"

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <new>
#include <poll.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace usb {
namespace {
constexpr size_t kHeader = offsetof(Message, data);
static_assert(kHeader + kMaxData <= DAVEOS_USB_PEER_SLOT);

SubspacePrivateChannel channel(const DaveosServiceChannel& c) {
  return {c.ccb_fd, c.buffer_fd, c.trigger_fd, c.num_slots, c.slot_size, c.user_id};
}
}  // namespace

uint64_t now_ms() {
  timespec t{};
  clock_gettime(CLOCK_MONOTONIC, &t);
  return uint64_t(t.tv_sec) * 1000 + t.tv_nsec / 1000000;
}

struct Peer::Ends {
  SubspaceSubscriber rx;
  SubspacePublisher tx;
};

Peer::Peer(int fd, uint32_t target) : fd_(fd), target_(target) {}
Peer::~Peer() { disconnect(); }

int Peer::trigger() const { return remote_ ? ends_->rx.poll_fd : -1; }

void Peer::disconnect() {
  if (!remote_) return;
  subspace_subscriber_close(&ends_->rx);
  subspace_publisher_close(&ends_->tx);
  local_ = remote_ = 0;
}

bool Peer::refresh() {
  if (!ends_) {
    ends_.reset(new (std::nothrow) Ends);
    if (!ends_) return false;
  }
  DaveosUsbPeer pair{};
  pair.target = target_;
  pair.local_generation = local_;
  pair.remote_generation = remote_;
  const long rc = syscall(SYS_ioctl, fd_, static_cast<long>(DAVEOS_SERVICE_IOC_USB_PEER),
                          &pair);
  if (rc == 0) return remote_ != 0;
  disconnect();
  if (rc < 0) return false;
  const auto rx = channel(pair.rx);
  const auto tx = channel(pair.tx);
  // Each attach consumes all of its descriptors, even on error.
  const bool got_rx = subspace_attach_subscriber(&rx, &ends_->rx);
  const bool got_tx = subspace_attach_publisher(&tx, &ends_->tx);
  if (!got_rx || !got_tx) {
    if (got_rx) subspace_subscriber_close(&ends_->rx);
    if (got_tx) subspace_publisher_close(&ends_->tx);
    return false;
  }
  local_ = pair.local_generation;
  remote_ = pair.remote_generation;
  return true;
}

// Only the event loop may switch generations, after invalidating its tokens.
bool Peer::current() const {
  DaveosUsbPeer pair{};
  pair.target = target_;
  pair.check_only = 1;
  pair.local_generation = local_;
  pair.remote_generation = remote_;
  return remote_ && syscall(SYS_ioctl, fd_, static_cast<long>(DAVEOS_SERVICE_IOC_USB_PEER),
                            &pair) == 0;
}

bool Peer::send(Message& msg) {
  if (!remote_ || msg.size > kMaxData) return false;
  msg.sender = local_;
  msg.receiver = remote_;
  auto* tx = &ends_->tx;
  const auto lease = subspace_acquire_publisher_buffer(tx);
  if (!lease.buffer) return false;
  const size_t bytes = kHeader + msg.size;
  if (bytes <= lease.buffer_size) {
    std::memcpy(lease.buffer, &msg, bytes);
    if (subspace_publish_publisher_buffer(tx, lease, bytes)) {
      const uint64_t one = 1;
      (void)!write(tx->poll_fd, &one, sizeof(one));
      return true; // Never replay a committed request if its wake was lost.
    }
  }
  (void)subspace_release_publisher_buffer(tx, lease);
  return false;
}

bool Peer::receive(Message& msg) {
  if (!remote_) return false;
  auto* rx = &ends_->rx;
  for (int i = 0; i < rx->num_slots; ++i) {
    SubspaceMessage raw{};
    if (!subspace_read_message(rx, &raw, false)) {
      uint64_t wakes;
      if (read(rx->poll_fd, &wakes, sizeof(wakes)) < 0 ||
          !subspace_read_message(rx, &raw, false)) return false;
    }
    const size_t n = raw.length;
    const bool fits = n >= kHeader && n <= kHeader + kMaxData;
    if (fits) std::memcpy(&msg, raw.buffer, n);
    (void)subspace_release_message(rx, &raw);
    if (fits && msg.version == kVersion && msg.id && msg.size == n - kHeader &&
        msg.sender == remote_ && msg.receiver == local_ && msg.deadline > now_ms() &&
        current())
      return true;
  }
  return false;
}

bool Peer::reply(Message& msg, int status) {
  if (!remote_ || msg.sender != remote_ || msg.receiver != local_ ||
      msg.deadline <= now_ms()) return false;
  if (!current()) return false;
  msg.status = status;
  if (status) msg.size = 0;
  return send(msg);
}

int Peer::call(Message& msg, int timeout_ms) {
  if (!remote_) return -ENODEV;
  if (timeout_ms <= 0 || msg.size > kMaxData) return -EINVAL;
  if (!current()) return -ENODEV;
  const auto op = msg.op;
  const auto id = ++next_id_;
  const uint64_t until = now_ms() + timeout_ms;
  msg.id = id;
  msg.deadline = until;
  msg.status = 0;
  if (!send(msg)) return -EAGAIN;
  for (;;) {
    if (!current()) return -ENODEV;
    const uint64_t now = now_ms();
    if (now >= until) break;
    if (receive(msg)) {
      if (msg.id != id || msg.op != op || msg.deadline != until) continue;
      return msg.status > 0 ? -EIO : msg.status;
    }
    pollfd p[] = {{trigger(), POLLIN, 0}, {fd_, 0, 0}};
    // Recheck the generation and the queue even after an interrupted wake.
    int rc = poll(p, 2, until - now > 50 ? 50 : static_cast<int>(until - now));
    if (rc < 0 && errno != EINTR) return -EIO;
    if (rc > 0 && p[1].revents) return -ENODEV;
  }
  // Advisory: a request may already have reached the device. The original
  // deadline also expires the operation if the cancel cannot be queued.
  msg.op = Op::Cancel;
  msg.id = id;
  msg.deadline = now_ms() + 100;
  msg.size = 0;
  (void)send(msg);
  return -ETIMEDOUT;
}
}  // namespace usb
