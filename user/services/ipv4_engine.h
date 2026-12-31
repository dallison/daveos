#pragma once

#include "ip_link.h"

#include <cerrno>
#include <cstring>

namespace netd {

// Owned by the netd event loop. Only link IDs survive a callback: an address
// change or device replacement must not inherit neighbors or partial packets.
class Ipv4Engine {
 public:
  explicit Ipv4Engine(IpLink& io) : io_(io) {}

  int route(Addr& src, const Addr& dst, std::string_view device, bool tcp,
            uint64_t ns) {
    Route path{};
    if (int rc = select(src, dst, device, tcp, ns, path)) return rc;
    src.ipv4 = path.src;
    return 0;
  }

  int send(const Addr& src, const Addr& dst, uint8_t proto, Bytes data,
           std::string_view device, uint64_t ns, uint64_t* link = nullptr) {
    if (data.size() > kMaxPayload) return -EMSGSIZE;
    Route path{};
    if (int rc = select(src, dst, device, proto == tcp_wire::kIpProtoTcp, ns, path))
      return rc;
    if (!Link::pin(path.link->id4, link)) return -EIO;
    return output(path, ns, dst.ipv4, proto, data);
  }

  int ping(const Addr& dst, uint32_t token, uint64_t ns, uint64_t& link) {
    Route path{};
    if (int rc = select(Addr{}, dst, {}, false, ns, path)) return rc;
    if (!Link::pin(path.link->id4, &link)) return -EIO;
    if (!unicast(*path.link, {dst.ipv4})) return -EINVAL;
    uint8_t request[16]{};
    FrameBuf b{request};
    b.u8(0, 8);
    b.be32(4, token);  // Identifier and sequence, echoed unchanged.
    for (size_t i = 8; i < sizeof(request); ++i)
      b.u8(i, static_cast<uint8_t>('a' + i - 8));
    b.be16(2, Checksum::of(request));
    if (int rc = output(path, ns, dst.ipv4, kIcmp, request)) return rc;
    // Even local replies are queued. Match the full return path before
    // calling pong(), whose token has no namespace or interface attached.
    Probe* slot = nullptr;
    for (Probe& p : probes_) {
      if (!p.peer) slot = &p;
      else if (p.token == token && p.ns == ns) {
        slot = &p;
        break;
      }
    }
    if (!slot) slot = &probes_[next_probe_++ % kProbes];
    *slot = {path.link->id4, ns, path.src, dst.ipv4, token};
    return 0;
  }

  void input(Link& link, uint64_t ns, Bytes ethernet) {
    input(link, ns, ethernet, false);
  }

  // Only the synthetic receive queue can vouch for a loopback source on
  // another interface. A packet's Ethernet source is not proof of origin.
  void input(Link& link, uint64_t ns, Bytes ethernet, bool local) {
    if (ethernet.size() < kEth || (ns && !link.lo())) return;
    FrameView eth{ethernet};
    const Mac sender = eth.mac(6);
    const Bytes ip = ethernet.subspan(kEth);
    if (eth.be16(12) == kEthArp) {
      if (!link.lo() && !local && link.addr) receive_arp(link, sender, ip);
      return;
    }
    if (eth.be16(12) != kEthIp || ip.size() < kHeader || ip[0] >> 4 != 4) return;
    FrameView h{ip};
    const size_t ihl = (ip[0] & 15u) * 4;
    const size_t total = h.be16(2);
    if (!ip[8] || ihl < kHeader || total < ihl || total > kMtu || total > ip.size() ||
        Checksum::of(ip.first(ihl))) return;
    const Addr4 src{h.be32(12)}, dst{h.be32(16)};
    const uint8_t proto = ip[9];
    if (ns && (!src.loopback() || !dst.loopback())) return;
    if (!link.lo() && (dst.loopback() || (src.loopback() && !local))) return;
    if (link.addr) {
      if (!owns(link, dst) && !dst.limited_broadcast()) return;
    } else if (proto != kIpProtoUdp) {
      return;  // DHCP offers may be unicast to the not-yet-configured address.
    }
    if (proto == tcp_wire::kIpProtoTcp) {
      // The TCP socket table belongs to the initial namespace. Filter even
      // the first fragment before allocating any shared reassembly state.
      if (ns || !owns(link, dst) || !unicast(link, dst) || !unicast(link, src))
        return;
    } else if (proto != kIpProtoUdp && proto != kIcmp) {
      return;
    }
    if (!local && !link.lo() && link.addr && src.same_net({link.addr}, link.mask))
      learn(link, src, sender);

    const uint16_t flags = h.be16(6);
    const size_t offset = (flags & 0x1fffu) * 8u;
    const bool more = (flags & 0x2000u) != 0;
    const Bytes data = ip.subspan(ihl, total - ihl);
    if (flags & 0x8000u) return;
    if (offset || more) {
      if (flags & 0x4000u) return;
      reassemble(link, ns, local, sender, src, dst, proto, h.be16(4),
                 ihl, offset, more, data);
    } else {
      deliver(link, ns, local, sender, src, dst, proto, data);
    }
  }

 private:
  static constexpr size_t kEth = 14, kHeader = 20, kMtu = 1500;
  static constexpr size_t kChunk = (kMtu - kHeader) / 8 * 8;
  static constexpr size_t kMaxPayload = 65535 - kHeader;
  static constexpr size_t kProbes = 64;
  static constexpr uint16_t kEthIp = 0x0800, kEthArp = 0x0806;
  static constexpr uint8_t kIcmp = 1;

  struct Route {
    Link* link;
    uint32_t src, next;
    bool local;
  };

  struct Probe {
    uint64_t link, ns;
    uint32_t address, peer, token;
  };

  static bool owns(const Link& link, Addr4 ip) {
    return link.addr && (link.addr == ip.host ||
           (link.lo() && ip.loopback() && ip.same_net({link.addr}, link.mask)));
  }

  static bool unicast(const Link& link, Addr4 ip) {
    // No directed broadcast on a /31 or /32.
    return ip.host >= 0x01000000u && ip.host < 0xe0000000u &&
           (link.mask >= 0xfffffffeu || ip.host != (link.addr | ~link.mask));
  }

  Link* owner(Addr4 ip) {
    for (Link& l : io_.links())
      if (owns(l, ip) && (!ip.loopback() || l.lo())) return &l;
    return nullptr;
  }

  Link* pick(Addr4 dst) {
    Link* fallback = nullptr;
    for (Link& l : io_.links()) {
      if (l.lo()) continue;
      if (dst.limited_broadcast()) return &l;  // Even before DHCP.
      if (!l.addr) continue;
      if (dst.same_net({l.addr}, l.mask)) return &l;
      if (!fallback || (!fallback->gateway && l.gateway)) fallback = &l;
    }
    return fallback;
  }

  int select(const Addr& from, const Addr& to, std::string_view device,
             bool tcp, uint64_t ns, Route& path) {
    if (from.family != kInet || to.family != kInet ||
        device.size() >= sizeof(Link::name)) return -EINVAL;
    const Addr4 dst{to.ipv4};
    if (ns && (tcp || !dst.loopback() || (from.ipv4 && !Addr4{from.ipv4}.loopback()) ||
               (!device.empty() && device != "lo"))) return -EACCES;
    Link* target = owner(dst);
    if (dst.loopback() && !target) return -ENETUNREACH;
    Link* preferred = target ? target : pick(dst);
    Link* out = nullptr;
    if (!device.empty()) {
      for (Link& l : io_.links())
        if (!l.name[device.size()] && !std::memcmp(l.name, device.data(), device.size()))
          out = &l;
      if (!out) return -ENOENT;
      if (target && target != out) return -ENETUNREACH;
    } else if (from.ipv4) {
      out = owner({from.ipv4});
    } else {
      out = preferred;
    }
    if (!out || (from.ipv4 && !owns(*out, {from.ipv4}))) return -EINVAL;
    const Addr4 src{from.ipv4 ? from.ipv4 : out->addr};
    if (ns && (!out->lo() || !src.loopback())) return -EACCES;
    if (tcp && (!preferred || !unicast(*preferred, dst) || !unicast(*out, src)))
      return -EINVAL;
    // Keep the bound source for the transport checksum, but inject local
    // traffic on the destination interface even when the two differ.
    if (target) {
      path = {target, src.host, dst.host, true};
      return out->addr ? 0 : -EINVAL;
    }
    if (dst.limited_broadcast()) {
      path = {out, src.host, dst.host, out->lo()};
      return 0;
    }
    if (!out->addr || out->lo() || src.loopback() || (tcp && !unicast(*out, dst)))
      return -EINVAL;
    const uint32_t next = dst.same_net(src, out->mask) ? dst.host : out->gateway;
    if (!next) return -ENETUNREACH;
    path = {out, src.host, next, false};
    return 0;
  }

  struct Neighbor {
    uint64_t id, expires;
    uint32_t ip;
    Mac mac;
  };

  void learn(Link& link, Addr4 ip, const Mac& mac) {
    if (!unicast(link, ip) || ip.loopback() || ip.host == link.addr ||
        (mac.bytes[0] & 1) || mac == Mac{} || mac == link.mac) return;
    Neighbor* slot = &neighbors_[0];
    for (Neighbor& n : neighbors_) {
      if (n.id == link.id4 && n.ip == ip.host) {
        slot = &n;
        break;
      }
      if (n.expires < slot->expires) slot = &n;
    }
    *slot = {link.id4, io_.now_ms() + 60000, ip.host, mac};
  }

  bool lookup(Link& link, uint32_t ip, Mac& mac) {
    for (const Neighbor& n : neighbors_) {
      if (n.id == link.id4 && n.ip == ip && n.expires > io_.now_ms()) {
        mac = n.mac;
        return true;
      }
    }
    return false;
  }

  int arp(Link& link, uint32_t target, const Mac* peer) {
    uint8_t frame[kEth + 28]{};
    FrameBuf b{frame};
    b.mac(0, peer ? *peer : Mac::broadcast());
    b.mac(6, link.mac);
    b.be16(12, kEthArp);
    b.be16(kEth, 1);
    b.be16(kEth + 2, kEthIp);
    b.u8(kEth + 4, 6);
    b.u8(kEth + 5, 4);
    b.be16(kEth + 6, peer ? 2 : 1);
    b.mac(kEth + 8, link.mac);
    b.be32(kEth + 14, link.addr);
    if (peer) b.mac(kEth + 18, *peer);
    b.be32(kEth + 24, target);
    return io_.frame(link, 0, frame, false);
  }

  void receive_arp(Link& link, const Mac& sender, Bytes data) {
    FrameView v{data};
    if (data.size() < 28 || v.be16(0) != 1 || v.be16(2) != kEthIp ||
        v.u8(4) != 6 || v.u8(5) != 4 || !(v.mac(8) == sender)) return;
    const uint16_t op = v.be16(6);
    if (op != 1 && op != 2) return;
    const Addr4 src{v.be32(14)};
    learn(link, src, sender);
    if (op == 1 && v.be32(24) == link.addr) (void)arp(link, src.host, &sender);
  }

  int output(const Route& path, uint64_t ns, uint32_t dst, uint8_t proto, Bytes data) {
    Link& link = *path.link;
    Mac mac = link.mac;
    if (Addr4{dst}.limited_broadcast()) {
      mac = Mac::broadcast();
    } else if (!path.local && !lookup(link, path.next, mac)) {
      // No payload or waiter is retained. The caller owns the retry timer.
      if (int rc = arp(link, path.next, nullptr)) return rc;
      return -EAGAIN;
    }
    if (proto == kIpProtoUdp) {
      if (int rc = io_.accept_udp(link, path.local)) return rc;
    }
    return transmit(link, ns, path.local, mac, path.src, dst, proto, data);
  }

  int transmit(Link& link, uint64_t ns, bool local, const Mac& mac,
               uint32_t src, uint32_t dst, uint8_t proto, Bytes data) {
    const uint16_t id = next_id_++;
    size_t offset = 0;
    do {
      const bool more = data.size() - offset > kChunk;
      const size_t count = more ? kChunk : data.size() - offset;
      uint8_t frame[kEth + kMtu];
      FrameBuf b{frame};
      b.mac(0, mac);
      b.mac(6, link.mac);
      b.be16(12, kEthIp);
      b.u8(kEth, 0x45);
      b.u8(kEth + 1, 0);
      b.be16(kEth + 2, static_cast<uint16_t>(kHeader + count));
      b.be16(kEth + 4, id);
      b.be16(kEth + 6, static_cast<uint16_t>(offset / 8 | (more ? 0x2000u : 0)));
      b.u8(kEth + 8, 64);
      b.u8(kEth + 9, proto);
      b.be16(kEth + 10, 0);
      b.be32(kEth + 12, src);
      b.be32(kEth + 16, dst);
      b.be16(kEth + 10, Checksum::of({frame + kEth, kHeader}));
      b.copy(kEth + kHeader, data.subspan(offset, count));
      if (int rc = io_.frame(link, ns, {frame, kEth + kHeader + count}, local))
        return rc;
      offset += count;
    } while (offset < data.size());
    return 0;
  }

  void deliver(Link& link, uint64_t ns, bool local, const Mac& sender,
               Addr4 src, Addr4 dst, uint8_t proto, Bytes data) {
    Addr from{}, to{};
    from.ipv4 = src.host;
    to.ipv4 = dst.host;
    if (proto != kIcmp) {
      if (data.size() >= (proto == kIpProtoUdp ? DAVEOS_UDP_HEADER : tcp_wire::kTcpHdr))
        io_.deliver(link, ns, from, to, proto, data);
      return;
    }
    if (data.size() < 8 || data[1] || Checksum::of(data)) return;
    if (data[0] == 0) {
      const uint32_t token = FrameView{data}.be32(4);
      for (Probe& p : probes_) {
        if (p.peer && p.peer == src.host && p.address == dst.host &&
            p.ns == ns && p.link == link.id4 && p.token == token) {
          p.peer = 0;
          io_.pong(token, from);
          break;
        }
      }
      return;
    }
    if (data[0] != 8 || data.size() > kChunk || !unicast(link, src)) return;
    uint8_t reply[kChunk];
    std::memcpy(reply, data.data(), data.size());
    FrameBuf b{reply};
    b.u8(0, 0);
    b.be16(2, 0);
    const Bytes echo{reply, data.size()};
    b.be16(2, Checksum::of(echo));
    // Return via the incoming Ethernet neighbor, including an off-link router.
    const uint32_t source = owns(link, dst) ? dst.host : link.addr;
    (void)transmit(link, ns, local || link.lo(), sender, source, src.host, kIcmp, echo);
  }

  struct Assembly {
    uint64_t expires = 0;
    uint64_t ns, link;
    bool local;
    Addr4 src, dst;
    uint8_t proto;
    uint16_t id;
    size_t limit, high, total, received;
    uint8_t data[kMaxPayload];
    // Offsets and all non-final lengths are multiples of eight. Only the
    // last block can be short; count each covered block exactly once.
    uint8_t have[(kMaxPayload + 7) / 8];
  };

  void reassemble(Link& link, uint64_t ns, bool local, const Mac& sender,
                  Addr4 src, Addr4 dst, uint8_t proto, uint16_t id, size_t ihl,
                  size_t offset, bool more, Bytes piece) {
    const size_t end = offset + piece.size();
    if (piece.empty() || end > kMaxPayload || (more && piece.size() % 8)) return;
    const uint64_t now = io_.now_ms();
    Assembly* oldest = &assemblies_[0];
    Assembly* slot = nullptr;
    for (Assembly& r : assemblies_) {
      if (r.expires > now && r.ns == ns && r.link == link.id4 && r.local == local &&
          r.src == src && r.dst == dst && r.proto == proto && r.id == id) {
        slot = &r;
        break;
      }
      if (r.expires < oldest->expires) oldest = &r;
    }
    Assembly& a = slot ? *slot : *oldest;
    if (!slot) {
      a.expires = now + 30000;
      a.ns = ns;
      a.link = link.id4;
      a.local = local;
      a.src = src;
      a.dst = dst;
      a.proto = proto;
      a.id = id;
      a.limit = kMaxPayload;
      a.high = a.total = a.received = 0;
      std::memset(a.have, 0, sizeof(a.have));
    }
    if (!offset) a.limit = 65535 - ihl;
    if (end > a.limit || a.high > a.limit ||
        (more && a.total && end >= a.total) ||
        (!more && (a.total ? end != a.total : end <= a.high))) {
      a.expires = 0;
      return;
    }
    if (!more) a.total = end;
    if (end > a.high) a.high = end;
    for (size_t pos = offset; pos < end; pos += 8) {
      const size_t n = end - pos < 8 ? end - pos : 8;
      if (a.have[pos / 8]) {
        if (std::memcmp(a.data + pos, piece.data() + (pos - offset), n)) {
          a.expires = 0;  // Conflicting overlap.
          return;
        }
      } else {
        a.have[pos / 8] = 1;
        a.received += n;
      }
    }
    std::memcpy(a.data + offset, piece.data(), piece.size());
    if (a.total && a.received == a.total) {
      deliver(link, ns, local, sender, src, dst, proto, {a.data, a.total});
      a.expires = 0;
    }
  }

  IpLink& io_;
  uint16_t next_id_ = 1;
  size_t next_probe_ = 0;
  Probe probes_[kProbes]{};
  Neighbor neighbors_[256]{};
  Assembly assemblies_[4];
};

}  // namespace netd
