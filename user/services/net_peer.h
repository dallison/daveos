#pragma once

#include "net_peer_abi.h"
#include "subspace.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <sys/syscall.h>
#include <unistd.h>

namespace netd {

/* Single event-loop owner. Refresh after poll (including on timeout) and
 * drain with receive(); neither side needs the other to have started. */
class NetPeer {
 public:
  NetPeer() = default;
  ~NetPeer() { disconnect(); }
  NetPeer(const NetPeer&) = delete;
  NetPeer& operator=(const NetPeer&) = delete;

  // NET selects a NIC advertised in its link snapshot. A NIC always
  // selects itself and refreshes when the NET generation changes.
  bool refresh(int endpoint_fd, uint64_t target = 0) {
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

  int trigger() const { return nic_generation_ ? ends_->rx.poll_fd : -1; }
  uint64_t nic_generation() const { return nic_generation_; }

  void disconnect() {
    if (!nic_generation_) return;
    subspace_subscriber_close(&ends_->rx);
    subspace_publisher_close(&ends_->tx);
    net_generation_ = nic_generation_ = 0;
  }

  bool receive(uint8_t* out, size_t capacity, size_t& length) {
    length = 0;
    if (!nic_generation_ || !out) return false;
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
        msg.length <= capacity) {
      std::memcpy(out, msg.buffer, msg.length);
      length = msg.length;
    }
    (void)subspace_release_message(rx, &msg);
    return length != 0;
  }

  bool send(const uint8_t* frame, size_t length) {
    if (!nic_generation_ || !frame || length < 14 || length > DAVEOS_NIC_SLOT_SIZE)
      return false;
    auto* tx = &ends_->tx;
    // An explicit lease never waits for a reliable subscriber to free a slot.
    auto lease = subspace_acquire_publisher_buffer(tx);
    if (!lease.buffer) return false;
    if (length > lease.buffer_size) {
      (void)subspace_release_publisher_buffer(tx, lease);
      return false;
    }
    std::memcpy(lease.buffer, frame, length);
    if (!subspace_publish_publisher_buffer(tx, lease, length)) {
      (void)subspace_release_publisher_buffer(tx, lease);
      return false;
    }
    // Private publishers have no Subspace-server subscriber trigger list.
    // Once committed, the frame is queued even if the wake is interrupted.
    const uint64_t one = 1;
    (void)!write(tx->poll_fd, &one, sizeof(one));
    return true;
  }

 private:
  static SubspacePrivateChannel channel(const DaveosServiceChannel& c) {
    return {c.ccb_fd, c.buffer_fd, c.trigger_fd, c.num_slots, c.slot_size, c.user_id};
  }

  // The Subspace clients contain large descriptor and buffer arrays.
  struct Ends {
    SubspaceSubscriber rx;
    SubspacePublisher tx;
  };
  std::unique_ptr<Ends> ends_;
  uint64_t net_generation_ = 0;
  uint64_t nic_generation_ = 0;
};

}  // namespace netd
