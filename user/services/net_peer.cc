#include "net_peer.h"

#include <cstring>
#include <new>
#include <sys/syscall.h>
#include <unistd.h>

namespace netd {

NetPeer::~NetPeer() { disconnect(); }

bool NetPeer::refresh(int endpoint_fd, uint64_t target) {
  if (!ends_) {
    ends_.reset(new (std::nothrow) Ends);
    if (!ends_) return false;
  }
  DaveosNetPeer peer{};
  peer.nic_generation = target ? target : nic_generation_;
  if (peer.nic_generation == nic_generation_) peer.net_generation = net_generation_;
  const long rc = syscall(SYS_ioctl, endpoint_fd,
                          static_cast<long>(DAVEOS_SERVICE_IOC_NET_PEER), &peer);
  if (rc == 0) return nic_generation_ != 0;
  disconnect();
  if (rc < 0) return false;

  const auto rx = channel(peer.rx);
  const auto tx = channel(peer.tx);
  // Both attach calls consume their descriptors, even on failure.
  const bool rx_ok = subspace_attach_subscriber(&rx, &ends_->rx);
  const bool tx_ok = subspace_attach_publisher(&tx, &ends_->tx);
  if (!rx_ok || !tx_ok) {
    if (rx_ok) subspace_subscriber_close(&ends_->rx);
    if (tx_ok) subspace_publisher_close(&ends_->tx);
    return false;
  }
  net_generation_ = peer.net_generation;
  nic_generation_ = peer.nic_generation;
  return true;
}

void NetPeer::disconnect() {
  if (!nic_generation_) return;
  subspace_subscriber_close(&ends_->rx);
  subspace_publisher_close(&ends_->tx);
  net_generation_ = nic_generation_ = 0;
}

bool NetPeer::receive(std::span<uint8_t> out, size_t& length) {
  length = 0;
  if (!nic_generation_ || out.empty()) return false;
  auto* rx = &ends_->rx;
  SubspaceMessage msg{};
  if (!subspace_read_message(rx, &msg, /*wait=*/false)) {
    // Keep the event pending while a bounded drain still has work.
    // Recheck the queue after clearing it to catch a racing publish.
    uint64_t count;
    if (read(rx->poll_fd, &count, sizeof(count)) < 0 ||
        !subspace_read_message(rx, &msg, /*wait=*/false))
      return false;
  }
  if (msg.length >= 14 && msg.length <= DAVEOS_NIC_SLOT_SIZE &&
      msg.length <= out.size()) {
    // The publisher still has a writable mapping. Parse only the snapshot.
    std::memcpy(out.data(), msg.buffer, msg.length);
    length = msg.length;
  }
  (void)subspace_release_message(rx, &msg);
  return length != 0;
}

SubspacePublisherBufferLease NetPeer::acquire() {
  if (!nic_generation_) return {};
  return subspace_acquire_publisher_buffer(&ends_->tx);
}

void NetPeer::release(SubspacePublisherBufferLease lease) {
  (void)subspace_release_publisher_buffer(&ends_->tx, lease);
}

bool NetPeer::publish(SubspacePublisherBufferLease lease, size_t length) {
  auto* tx = &ends_->tx;
  if (length < 14 || length > DAVEOS_NIC_SLOT_SIZE || length > lease.buffer_size ||
      !subspace_publish_publisher_buffer(tx, lease, length)) {
    release(lease);
    return false;
  }
  // Private publishers have no Subspace-server subscriber trigger list.
  // Once committed, the frame is queued even if the wake is interrupted.
  const uint64_t one = 1;
  (void)!write(tx->poll_fd, &one, sizeof(one));
  return true;
}

bool NetPeer::send(EthernetFrame frame) {
  if (!frame.fits(DAVEOS_NIC_SLOT_SIZE)) return false;
  auto lease = acquire();
  if (!lease.buffer) return false;
  if (frame.size() > lease.buffer_size) {
    release(lease);
    return false;
  }
  frame.copy_to(lease.buffer);
  return publish(lease, frame.size());
}

SubspacePrivateChannel NetPeer::channel(const DaveosServiceChannel& c) {
  return {c.ccb_fd, c.buffer_fd, c.trigger_fd, c.num_slots, c.slot_size, c.user_id};
}

}  // namespace netd
