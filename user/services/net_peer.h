#pragma once

#include "ethernet_frame.h"
#include "net_peer_abi.h"
#include "subspace.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace netd {

/* Single event-loop owner. Refresh after poll (including on timeout) and
 * drain with receive(); neither side needs the other to have started. */
class NetPeer {
 public:
  NetPeer() = default;
  ~NetPeer();
  NetPeer(const NetPeer&) = delete;
  NetPeer& operator=(const NetPeer&) = delete;

  // NET selects a NIC advertised in its link snapshot. A NIC always
  // selects itself and refreshes when the NET generation changes.
  bool refresh(int endpoint_fd, uint64_t target = 0);
  int trigger() const { return nic_generation_ ? ends_->rx.poll_fd : -1; }
  uint64_t nic_generation() const { return nic_generation_; }

  void disconnect();
  bool receive(std::span<uint8_t> out, size_t& length);

  // A synchronous producer must finish or release before the next refresh.
  uint64_t net_generation() const { return net_generation_; }
  SubspacePublisherBufferLease acquire();
  void release(SubspacePublisherBufferLease lease);

  // Consumes the lease even on failure.
  bool publish(SubspacePublisherBufferLease lease, size_t length);
  bool send(EthernetFrame frame);
  bool send(const uint8_t* frame, size_t length) {
    return frame && send({{frame, length}});
  }

 private:
  static SubspacePrivateChannel channel(const DaveosServiceChannel& c);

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
