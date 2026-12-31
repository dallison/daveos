#pragma once

#include "ipv4_engine.h"
#include "ipv6_engine.h"
#include "net_peer.h"
#include "packet_engine.h"
#include "service.h"

#include <memory>

namespace netd {

class Engine;
class UdpEngine;
struct UdpSocket;
struct UdpOutput;

// All link, neighbor and transport state belongs to one endpoint generation.
// The kernel retains only a checkpoint for NETIF queries and crash recovery.
class Network final : public IpLink {
  using Endpoint = daveos::service::Endpoint;
  using Request = daveos::service::Request;
  using Reply = daveos::service::Reply;

 public:
  Network(Endpoint& ep, Transport& io, Engine& tcp, UdpEngine& udp);

  PacketEngine packets;
  std::span<Link> links() override { return {links_, count_}; }
  uint64_t now_ms() override { return now_; }
  std::span<const NetPeer> peers() const { return peers_; }
  bool queued() const { return queued_ != 0; }

  bool refresh(uint64_t now);
  int route(Addr& src, const Addr& dst, std::string_view device, bool tcp, uint64_t ns);
  void emit(const Addr& src, const Addr& dst, Bytes segment);

  // Keep only owned data and scalar IDs across a retry, never a request
  // view, socket pointer or Subspace lease. A cancel removes the whole job.
  bool datagram(const Request& req, UdpSocket& s, const UdpOutput& tx);
  bool control(const Request& req);
  void cancel(uint64_t id);

  // Bound work per iteration so a busy link can't starve socket requests.
  bool drain();
  void builtin(const SubspaceMessage& msg);
  bool timers(int& timeout);

 private:
  NetPeer* peer_for(uint64_t generation);

  struct Pending {
    uint64_t id = 0, generation = 0, ns = 0, deadline = 0, retry = 0, link = 0;
    uint32_t token = 0;
    Addr src{}, dst{};
    char device[16]{};
    size_t size = 0;
    std::unique_ptr<uint8_t[]> data;
  };

  Pending* allocate(const Request& req);
  bool finish(Pending& p, int rc);

  // The IP engine calls this once, after neighbor resolution but before
  // publishing the first fragment. A signal can cancel the send up to this
  // point. After acceptance a link drop must never trigger a second send.
  Pending* sending_ = nullptr;
  int accept_udp(const Link& link, bool local) override;

  bool attempt(Pending& p);
  void pong(uint32_t token, const Addr& src) override;

  // Use the same comparison for a configuration RPC and its later snapshot.
  void assign_ids(Link& l);
  bool save(const Link& l);
  void changed6(Link& l) override;

  void input(Link& l, uint64_t ns, Bytes ethernet, bool local);
  int frame(Link& l, uint64_t ns, EthernetFrame bytes, bool local) override;

  void deliver(Link& l, uint64_t ns, const Addr& src, const Addr& dst, uint8_t proto,
               Bytes data) override;

  Endpoint& ep_;
  Engine& tcp_;
  UdpEngine& udp_;
  Ipv4Engine v4_;
  Ipv6Engine v6_;
  NetPeer peers_[DAVEOS_NETNIC_MAX];
  DaveosNetLinks snapshot_{};
  Link links_[DAVEOS_NET_LINK_MAX]{};
  DaveosNetCounts counts_[DAVEOS_NET_LINK_MAX]{};
  uint64_t account_at_ = 0;
  size_t count_ = 0;
  uint64_t now_ = 0, next_id_ = 0;
  bool alive_ = true;
  uint32_t sequence_ = 0;
  Pending pending_[32];
  struct LocalFrame {
    uint64_t link, ns;
    size_t size;
    uint8_t bytes[DAVEOS_NET_FRAME_MAX];
  };
  static constexpr size_t kFrames = 128;
  LocalFrame loop_[kFrames];
  size_t head_ = 0, queued_ = 0;
};

}  // namespace netd
