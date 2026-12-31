#pragma once

#include "ipv4_engine.h"
#include "ipv6_engine.h"
#include "net_peer.h"
#include "packet_engine.h"
#include "tcp_engine.h"
#include "udp_engine.h"

namespace netd {

// All link, neighbor and transport state belongs to one endpoint generation.
// The kernel retains only a checkpoint for NETIF queries and crash recovery.
class Network final : public IpLink {
  using Endpoint = daveos::service::Endpoint;
  using Request = daveos::service::Request;
  using Reply = daveos::service::Reply;

 public:
  Network(Endpoint& ep, Transport& io, Engine& tcp, UdpEngine& udp)
      : packets(io), ep_(ep), tcp_(tcp), udp_(udp), v4_(*this), v6_(*this) {}

  PacketEngine packets;
  std::span<Link> links() override { return {links_, count_}; }
  uint64_t now_ms() override { return now_; }
  std::span<const NetPeer> peers() const { return peers_; }
  bool queued() const { return queued_ != 0; }

  bool refresh(uint64_t now) {
    now_ = now;
    const uint64_t old = snapshot_.revision;
    if (syscall(SYS_ioctl, ep_.fd(), static_cast<long>(DAVEOS_SERVICE_IOC_NET_LINKS),
                &snapshot_) < 0) return false;
    if (now >= account_at_ || old != snapshot_.revision) {
      for (size_t i = 0; i < count_; ++i) {
        auto& c = counts_[i];
        if (!c.rx_packets && !c.tx_packets) continue;
        c.cookie = links_[i].cookie;
        (void)syscall(SYS_ioctl, ep_.fd(), static_cast<long>(DAVEOS_SERVICE_IOC_NET_ACCOUNT), &c);
        c = {};
      }
      account_at_ = now + 50;
    }
    if (old != snapshot_.revision) {
      if (snapshot_.count > DAVEOS_NET_LINK_MAX) return false;
      Link next[DAVEOS_NET_LINK_MAX]{};
      for (size_t i = 0; i < snapshot_.count; ++i) {
        const auto& row = snapshot_.links[i];
        Link& l = next[i];
        l.cookie = row.cookie;
        l.nic_generation = row.nic_generation;
        std::memcpy(l.name, row.name, sizeof(l.name));
        l.mac = Mac::load(row.mac);
        l.addr = row.config.addr;
        l.mask = row.config.mask;
        l.gateway = row.config.gateway;
        l.addr6 = Addr6::load(row.config.addr6);
        l.gateway6 = Addr6::load(row.config.gateway6);
        l.prefix = row.config.prefix;
        if (snapshot_.ipv6 && !l.prefix) {
          l.addr6 = l.lo() ? Addr6::loopback_addr() : Ipv6Engine::link_local(l.mac);
          l.prefix = l.lo() ? 128 : 64;
          if (!save(l)) snapshot_.revision = 0;
        }
        assign_ids(l);
      }
      count_ = snapshot_.count;
      std::memcpy(links_, next, count_ * sizeof(Link));
      // Registry order changes on hotplug. Keep the surviving mappings
      // and their queued frames, even if their row moved.
      for (auto& peer : peers_) {
        if (!peer.nic_generation()) continue;
        bool present = false;
        for (const auto& l : links())
          if (l.nic_generation == peer.nic_generation()) present = true;
        if (!present) peer.disconnect();
      }
    }
    // Retry failed attaches even without a revision change: the device
    // can appear in NET_LINKS just before its peer is published.
    for (const auto& l : links()) {
      if (!l.nic_generation || peer_for(l.nic_generation)) continue;
      if (auto* idle = peer_for(0)) idle->refresh(ep_.fd(), l.nic_generation);
    }
    return true;
  }

  int route(Addr& src, const Addr& dst, std::string_view device, bool tcp, uint64_t ns) {
    if (dst.family == kInet) return v4_.route(src, dst, device, tcp, ns);
    if (!snapshot_.ipv6) return -EAFNOSUPPORT;
    return v6_.route(src, dst, device, tcp, ns);
  }

  void emit(const Addr& src, const Addr& dst, Bytes segment) {
    // TCP has its own retransmission timer, including on a cold neighbor cache.
    if (dst.family == kInet) v4_.send(src, dst, kIpProtoTcp, segment, {}, 0);
    else if (snapshot_.ipv6) v6_.send(src, dst, kIpProtoTcp, segment, {}, 0);
  }

  // Keep only owned data and scalar IDs across a retry, never a request
  // view, socket pointer or Subspace lease. A cancel removes the whole job.
  bool datagram(const Request& req, UdpSocket& s, const UdpOutput& tx) {
    auto* job = allocate(req);
    if (!job) return ep_.reply(req, -ENOMEM);
    job->size = DAVEOS_UDP_HEADER + req.payload_size();
    job->data.reset(new (std::nothrow) uint8_t[job->size]);
    if (!job->data) return finish(*job, -ENOMEM);
    std::memcpy(job->data.get(), tx.header, DAVEOS_UDP_HEADER);
    if (req.payload_size())
      std::memcpy(job->data.get() + DAVEOS_UDP_HEADER, ep_.payload(), req.payload_size());
    job->src = tx.src;
    job->dst = tx.dst;
    job->ns = s.netns;
    std::memcpy(job->device, s.device, sizeof(s.device));
    job->deadline = now_ + std::min<uint32_t>(1000, req.sock_sendto().resolve_ms());
    return attempt(*job);
  }

  bool control(const Request& req) {
    const auto& ctl = req.driver_io();
    const auto op = ctl.op();
    if (op == DAVEOS_NET_SET4 || op == DAVEOS_NET_SET6 ||
        op == DAVEOS_NET_ADDRESS4 || op == DAVEOS_NET_GATEWAY4) {
      if (req.payload_size() != sizeof(DaveosNetLink)) return ep_.reply(req, -EINVAL);
      DaveosNetLink row{};
      std::memcpy(&row, ep_.payload(), sizeof(row));
      for (Link& l : links()) {
        if (l.cookie != row.cookie) continue;
        Link next = l;
        if (op == DAVEOS_NET_SET4 || op == DAVEOS_NET_ADDRESS4) {
          next.addr = row.config.addr;
          next.mask = row.config.mask;
        }
        if (op == DAVEOS_NET_SET4 || op == DAVEOS_NET_GATEWAY4)
          next.gateway = row.config.gateway;
        if (op == DAVEOS_NET_SET6) {
          next.addr6 = Addr6::load(row.config.addr6);
          next.gateway6 = Addr6::load(row.config.gateway6);
          next.prefix = row.config.prefix ? row.config.prefix : 64;
          if (!snapshot_.ipv6 || next.addr6.unspec() || next.prefix > 128)
            return ep_.reply(req, -EINVAL);
          if (next.addr6.loopback()) next.prefix = 128;
        }
        if (!save(next)) return ep_.reply(req, -EIO);
        assign_ids(next);
        l = next;
        return ep_.reply(req, 0);
      }
      return ep_.reply(req, -ENOENT);
    }
    Addr dst{};
    if (op == DAVEOS_NET_PING4 && req.payload_size() == 4) {
      std::memcpy(&dst.ipv4, ep_.payload(), 4);
    } else if (op == DAVEOS_NET_PING6 && snapshot_.ipv6 && req.payload_size() == 16) {
      dst.family = kInet6;
      std::memcpy(dst.ipv6, ep_.payload(), 16);
    } else {
      return ep_.reply(req, -EINVAL);
    }
    auto* job = allocate(req);
    if (!job) return ep_.reply(req, -ENOMEM);
    job->dst = dst;
    job->token = ++sequence_;
    if (!job->token) job->token = ++sequence_;
    job->deadline = now_ + std::min<uint32_t>(ctl.arg0(), 4500);
    return attempt(*job);
  }

  void cancel(uint64_t id) {
    for (auto& p : pending_) if (p.id == id) p = {};
  }

  // Bound work per iteration so a busy link can't starve socket requests.
  bool drain() {
    for (int n = 0; n < 64 && queued_; ++n) {
      auto& f = loop_[head_];
      for (auto& l : links()) {
        if (l.id4 == f.link || l.id6 == f.link) input(l, f.ns, {f.bytes, f.size}, true);
      }
      head_ = (head_ + 1) % kFrames;
      --queued_;
    }
    uint8_t bytes[DAVEOS_NET_FRAME_MAX];
    size_t len;
    for (auto& l : links()) {
      if (!l.nic_generation) continue;
      auto* peer = peer_for(l.nic_generation);
      if (!peer) continue;
      for (int n = 0; n < 32 && peer->receive(bytes, sizeof(bytes), len); ++n)
        input(l, 0, {bytes, len}, false);
    }
    return alive_;
  }

  void builtin(const SubspaceMessage& msg) {
    DaveosNetFrame f{};
    if (msg.length < sizeof(f) + 14 || msg.length > sizeof(f) + DAVEOS_NET_FRAME_MAX) return;
    std::memcpy(&f, msg.buffer, sizeof(f));
    for (auto& l : links()) {
      if (l.cookie != f.cookie || l.nic_generation || l.lo()) continue;
      const auto* bytes = static_cast<const uint8_t*>(msg.buffer);
      input(l, 0, {bytes + sizeof(f), msg.length - sizeof(f)}, false);
    }
  }

  bool timers(int& timeout) {
    // Device hotplug and peer reattachment also work without traffic.
    if (timeout < 0 || timeout > 50) timeout = 50;
    for (auto& p : pending_) {
      if (!p.id) continue;
      if (now_ >= p.deadline) {
        if (!finish(p, -EAGAIN)) return false;
        continue;
      }
      if (now_ >= p.retry && !attempt(p)) return false;
      if (p.id) timeout = std::min(timeout, static_cast<int>(std::min(p.retry, p.deadline) - now_));
    }
    return alive_;
  }

 private:
  NetPeer* peer_for(uint64_t generation) {
    for (auto& peer : peers_)
      if (peer.nic_generation() == generation) return &peer;
    return nullptr;
  }

  struct Pending {
    uint64_t id = 0, generation = 0, ns = 0, deadline = 0, retry = 0, link = 0;
    uint32_t token = 0;
    Addr src{}, dst{};
    char device[16]{};
    size_t size = 0;
    std::unique_ptr<uint8_t[]> data;
  };

  Pending* allocate(const Request& req) {
    for (auto& p : pending_) {
      if (p.id) continue;
      p.id = req.request_id();
      p.generation = req.generation();
      return &p;
    }
    return nullptr;
  }

  bool finish(Pending& p, int rc) {
    const auto id = p.id, generation = p.generation;
    p = {};
    return ep_.send(generation, id, rc, [](Reply&) {});
  }

  // The IP engine calls this once, after neighbor resolution but before
  // publishing the first fragment. A signal can cancel the send up to this
  // point. After acceptance a link drop must never trigger a second send.
  Pending* sending_ = nullptr;
  int accept_udp(const Link& link, bool local) override {
    if (!sending_) return -EIO;
    if (local && queued_ == kFrames) return -ENOBUFS;
    if (!local && link.nic_generation && !peer_for(link.nic_generation)) return -EAGAIN;
    auto& p = *sending_;
    const auto count = p.size - DAVEOS_UDP_HEADER;
    bool delivered;
    if (!ep_.commit_socket(p.generation, p.id, [count](Reply& msg) {
          msg.mutable_written()->set_count(count);
        }, delivered)) alive_ = false;
    p.id = 0;
    return delivered ? 0 : -EIO;
  }

  bool attempt(Pending& p) {
    int rc;
    if (p.token) {
      rc = p.dst.family == kInet ? v4_.ping(p.dst, p.token, 0, p.link)
                                 : v6_.ping(p.dst, p.token, 0, p.link);
      if (!rc) {
        p.retry = p.deadline;  // Sent: wait for pong, do not send a second echo.
        return true;
      }
    } else {
      const Bytes udp{p.data.get(), p.size};
      sending_ = &p;
      rc = p.dst.family == kInet
          ? v4_.send(p.src, p.dst, kIpProtoUdp, udp, p.device, p.ns, &p.link)
          : v6_.send(p.src, p.dst, kIpProtoUdp, udp, p.device, p.ns, &p.link);
      sending_ = nullptr;
      if (!p.id) {
        p = {};
        return alive_;
      }
    }
    if (rc != -EAGAIN || now_ >= p.deadline) return finish(p, rc);
    p.retry = now_ + 50;
    return true;
  }

  void pong(uint32_t token, const Addr& src) override {
    for (auto& p : pending_) {
      if (p.id && p.token == token && p.dst == src) {
        if (!finish(p, 0)) alive_ = false;
        return;
      }
    }
  }

  // Use the same comparison for a configuration RPC and its later snapshot.
  void assign_ids(Link& l) {
    l.id4 = l.id6 = 0;
    for (const auto& prev : links()) {
      if (prev.cookie != l.cookie || prev.nic_generation != l.nic_generation ||
          prev.mac != l.mac) continue;
      if (prev.addr == l.addr && prev.mask == l.mask && prev.gateway == l.gateway)
        l.id4 = prev.id4;
      if (prev.addr6 == l.addr6 && prev.gateway6 == l.gateway6 && prev.prefix == l.prefix)
        l.id6 = prev.id6;
      break;
    }
    if (!l.id4) l.id4 = ++next_id_;
    if (!l.id6) l.id6 = ++next_id_;
  }

  bool save(const Link& l) {
    DaveosNetLink row{};
    row.cookie = l.cookie;
    std::memcpy(row.name, l.name, sizeof(row.name));
    row.config.addr = l.addr;
    row.config.mask = l.mask;
    row.config.gateway = l.gateway;
    l.addr6.store(row.config.addr6);
    l.gateway6.store(row.config.gateway6);
    row.config.prefix = l.prefix;
    return syscall(SYS_ioctl, ep_.fd(), static_cast<long>(DAVEOS_SERVICE_IOC_NET_SAVE),
                   &row) >= 0;
  }

  void changed6(Link& l) override {
    l.id6 = ++next_id_;
    if (!save(l)) snapshot_.revision = 0;
  }

  void input(Link& l, uint64_t ns, Bytes ethernet, bool local) {
    if (!ns && (local || l.nic_generation)) {
      auto& c = counts_[&l - links_];
      ++c.rx_packets;
      c.rx_bytes += ethernet.size();
    }
    packets.note(ns, l.name, ethernet);
    if (ethernet.size() < 14) return;
    if (be16(ethernet.data() + 12) == 0x86dd) {
      if (snapshot_.ipv6) v6_.input(l, ns, ethernet);
    } else {
      v4_.input(l, ns, ethernet, local);
    }
  }

  int frame(Link& l, uint64_t ns, Bytes bytes, bool local) override {
    if (bytes.size() < 14 || bytes.size() > DAVEOS_NET_FRAME_MAX) return -EINVAL;
    if (ns && (!local || !l.lo())) return -EACCES;
    if (local) {
      if (queued_ == kFrames) return -ENOBUFS;
      auto& f = loop_[(head_ + queued_++) % kFrames];
      f.ns = ns;
      f.link = be16(bytes.data() + 12) == 0x86dd ? l.id6 : l.id4;
      f.size = bytes.size();
      std::memcpy(f.bytes, bytes.data(), bytes.size());
    } else if (l.nic_generation) {
      auto* peer = peer_for(l.nic_generation);
      if (!peer) return -EAGAIN;
      if (!peer->send(bytes.data(), bytes.size())) return -ENOBUFS;
    } else {
      if (l.lo()) return -EINVAL;
      auto& pub = ep_.rx_publisher();
      auto lease = subspace_acquire_publisher_buffer(&pub);
      if (!lease.buffer) return -ENOBUFS;
      DaveosNetFrame f{l.cookie};
      auto* buf = static_cast<uint8_t*>(lease.buffer);
      std::memcpy(buf, &f, sizeof(f));
      std::memcpy(buf + sizeof(f), bytes.data(), bytes.size());
      if (!subspace_publish_publisher_buffer(&pub, lease, sizeof(f) + bytes.size())) {
        (void)subspace_release_publisher_buffer(&pub, lease);
        return -EIO;
      }
      if (!ep_.ring_doorbell()) return -EIO;
    }
    if (!ns && (local || l.nic_generation)) {
      auto& c = counts_[&l - links_];
      ++c.tx_packets;
      c.tx_bytes += bytes.size();
    }
    packets.note(ns, l.name, bytes);
    return 0;
  }

  void deliver(Link& l, uint64_t ns, const Addr& src, const Addr& dst,
               uint8_t proto, Bytes data) override {
    if (!ns && proto == kIpProtoTcp && data.size() >= kTcpHdr) tcp_.input(src, dst, data);
    if (proto == kIpProtoUdp) udp_.input(ns, l.name, src, dst, data);
  }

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
