#pragma once

#include "ip_link.h"

#include <array>
#include <cerrno>
#include <cstring>

namespace netd {

// One netd event loop owns this stack. Only link IDs, never pointers into
// links() or spans into receive buffers, survive a call.
class Ipv6Engine {
 public:
  explicit Ipv6Engine(IpLink& io) : io_(io) {}

  static Addr6 link_local(Mac mac) { return Addr6::link_local_from(mac); }

  int route(Addr& src, const Addr& dst, std::string_view device, bool tcp,
            uint64_t ns) {
    Path path{};
    if (int rc = select(path, src, dst, device, tcp, ns)) return rc;
    path.src.store(src.ipv6);
    return 0;
  }

  int send(const Addr& src, const Addr& dst, uint8_t proto, Bytes data,
           std::string_view device, uint64_t ns, uint64_t* link = nullptr) {
    if (data.size() > kMaxPayload || proto == kFragment) return -EINVAL;
    Path path{};
    if (int rc = select(path, src, dst, device, proto == tcp_wire::kIpProtoTcp, ns))
      return rc;
    if (!Link::pin(path.link->id6, link)) return -EIO;
    return output(path, proto, data);
  }

  int ping(const Addr& dst, uint32_t token, uint64_t ns, uint64_t& link) {
    Addr src{};
    src.family = kInet6;
    Path path{};
    if (int rc = select(path, src, dst, {}, false, ns)) return rc;
    if (!Link::pin(path.link->id6, &link)) return -EIO;
    if (path.dst.multicast()) return -EINVAL;
    std::array<uint8_t, 16> body{};
    FrameBuf b{body};
    b.u8(0, kEcho);
    b.be32(4, token);  // Echo identifier and sequence.
    for (size_t i = 8; i < body.size(); ++i) b.u8(i, 'a' + i - 8);
    b.be16(2, Checksum::upper(path.src, path.dst, kIcmp, body));
    if (int rc = output(path, kIcmp, body)) return rc;
    // pong() has no namespace argument. Match the return path here before
    // handing a token back to the request owner.
    const Probe sent{path.link->id6, ns, path.src, path.dst, token};
    Probe* slot = nullptr;
    for (auto& p : probes_) {
      if (p.peer.unspec()) {
        slot = &p;
      } else if (p.token == token) {
        slot = &p;
        break;
      }
    }
    if (!slot) slot = &probes_[next_probe_++ % probes_.size()];
    *slot = sent;
    return 0;
  }

  void input(Link& link, uint64_t ns, Bytes ethernet) {
    if (ethernet.size() < kHeader || (ns && !link.lo())) return;
    FrameView v{ethernet};
    if (v.be16(12) != kEthType || (v.u8(14) >> 4) != 6) return;
    const size_t size = v.be16(18);
    uint8_t next = v.u8(20);
    const uint8_t hop = v.u8(21);
    const Addr6 src = v.addr6(22), dst = v.addr6(38);
    if (!hop || size > kMaxFrame - kHeader || size > ethernet.size() - kHeader ||
        src.multicast() || src.v4_mapped() || (!link.lo() && src.loopback()))
      return;
    if (ns && (!src.loopback() || !dst.loopback())) return;
    if (!for_us(link, dst)) {
      // A connection bound to ::1 and targeting another address of this
      // host travels on lo. Never admit ::1 from a physical interface.
      if (!link.lo() || !src.loopback() || !owned_here(dst)) return;
    }
    Bytes data = ethernet.subspan(kHeader, size);
    for (unsigned n = 0; next == 0 || next == 43 || next == 60; ++n) {
      if (n == 8 || data.size() < 8) return;
      const size_t len = (static_cast<size_t>(data[1]) + 1) * 8;
      if (len > data.size() || (next == 43 && data[3])) return;
      next = data[0];
      data = data.subspan(len);
    }
    const Mac mac = v.mac(6);
    if (next == kFragment) {
      if (!src.unspec() && !dst.multicast())
        reassemble(link, ns, mac, src, dst, hop, data);
      return;
    }
    upper(link, ns, mac, src, dst, next, hop, data, false);
  }

 private:
  static constexpr uint16_t kEthType = 0x86dd;
  static constexpr size_t kHeader = 14 + 40, kMaxFrame = 14 + 1500;
  static constexpr size_t kMaxPayload = 65535, kFragHeader = 8;
  static constexpr size_t kChunk = (kMaxFrame - kHeader - kFragHeader) / 8 * 8;
  static constexpr uint8_t kFragment = 44, kIcmp = 58;
  static constexpr uint8_t kEcho = 128, kReply = 129;
  static constexpr uint8_t kRa = 134, kNs = 135, kNa = 136;
  static constexpr uint8_t kHop = 64, kNdHop = 255;

  struct Path {
    Link* link;
    uint64_t ns;
    Addr6 src, dst;
    bool local;
  };
  struct Neighbor {
    uint64_t link, learned;
    Addr6 ip;
    Mac mac;
  };
  struct Probe {
    uint64_t link, ns;
    Addr6 local, peer;
    uint32_t token;
  };
  struct Assembly {
    uint64_t link, ns, started;
    Addr6 src, dst;
    uint32_t id;
    uint8_t proto;
    size_t received, end, total;
    // All fragment starts and all non-final ends are eight-byte aligned.
    uint8_t have[(kMaxPayload + 7) / 8];
    uint8_t data[kMaxPayload];
  };

  IpLink& io_;
  std::array<Neighbor, 64> neighbors_{};
  std::array<Probe, 64> probes_{};
  std::array<Assembly, 4> assemblies_{};
  size_t next_probe_ = 0;
  uint32_t next_fragment_ = 1;

  static Addr address(const Addr6& ip) {
    Addr a{};
    a.family = kInet6;
    ip.store(a.ipv6);
    return a;
  }

  static bool unicast(const Addr6& ip) {
    return !ip.unspec() && !ip.multicast() && !ip.v4_mapped();
  }

  // Link holds the preferred address. A configured global address or a
  // SLAAC prefix does not remove the interface's link-local address.
  static Addr6 scoped(const Link& link) {
    return link.addr6.link_local() ? link.addr6 : link_local(link.mac);
  }

  static bool owns(const Link& link, const Addr6& ip) {
    if (link.lo()) return ip.loopback() && link.addr6 == ip;
    return unicast(ip) && !ip.loopback() && (ip == link.addr6 || ip == scoped(link));
  }

  bool owned_here(const Addr6& ip) {
    for (auto& link : io_.links()) if (owns(link, ip)) return true;
    return false;
  }

  static bool for_us(const Link& link, const Addr6& dst) {
    if (!dst.multicast()) return owns(link, dst);
    return dst.all_nodes() ||
           (!link.addr6.unspec() && dst == link.addr6.solicited_node()) ||
           (!link.lo() && dst == scoped(link).solicited_node());
  }

  static bool on_link(const Link& link, const Addr6& dst) {
    return dst.link_local() || dst.multicast() ||
           (link.prefix && !link.addr6.unspec() && !link.addr6.link_local() &&
            dst.prefix_eq(link.addr6, link.prefix));
  }

  static Addr6 source(const Link& link, const Addr6& dst) {
    if (!link.lo() && (dst.link_local() || (dst.multicast() && dst.bytes[1] == 2) ||
                       link.addr6.unspec()))
      return scoped(link);
    return link.addr6;
  }

  int select(Path& path, const Addr& from, const Addr& to, std::string_view device,
             bool tcp, uint64_t ns) {
    if (to.family != kInet6 || from.family != kInet6) return -EINVAL;
    const Addr6 dst = Addr6::load(to.ipv6);
    Addr6 src = Addr6::load(from.ipv6);
    if (dst.unspec() || dst.v4_mapped() || (tcp && dst.multicast())) return -EINVAL;
    // The TCP socket table is initial-namespace only.
    if (ns && (tcp || !dst.loopback() || (!src.unspec() && !src.loopback()) ||
               (!device.empty() && device != "lo"))) return -EACCES;

    Link* out = nullptr;
    Link* gateway = nullptr;
    bool local = false;
    for (auto& link : io_.links()) {
      if (ns && !link.lo()) continue;
      const bool bound = device.empty() ||
          (device.size() < sizeof(link.name) && !link.name[device.size()] &&
           !std::memcmp(device.data(), link.name, device.size()));
      if (owns(link, dst)) {
        local = true;
        if (!bound) continue;
        out = &link;
        break;
      }
      if (!bound || link.lo() || dst.loopback()) continue;
      // A bound source (including a TCP reply's local address) selects
      // the wire link before comparing on-link prefixes or gateways.
      if (!src.unspec() && !owns(link, src)) continue;
      if (on_link(link, dst)) {
        if (!out || (!dst.link_local() && !dst.multicast() && link.prefix > out->prefix))
          out = &link;
      } else if (!gateway && unicast(link.gateway6) && !link.gateway6.loopback()) {
        gateway = &link;
      }
    }
    // A device bind must never turn a local address into a wire destination.
    if (local && (!out || !owns(*out, dst))) return -ENETUNREACH;
    if (!out) out = gateway;
    if (!out) return -ENETUNREACH;
    if (src.unspec()) src = source(*out, dst);
    if (!unicast(src)) return -EINVAL;
    if (!owns(*out, src)) {
      if (!local || !device.empty() || !owned_here(src)) return -EINVAL;
      if (src.loopback()) {
        for (auto& link : io_.links()) if (link.lo()) out = &link;
      }
    }
    path = {out, ns, src, dst, local};
    return 0;
  }

  // Private namespaces only use lo, which never learns or resolves neighbors.
  void learn(const Link& link, const Addr6& ip, Mac mac) {
    if (link.lo() || !unicast(ip) || ip.loopback() || owns(link, ip) ||
        (mac.bytes[0] & 1) || mac == Mac{}) return;
    Neighbor* slot = &neighbors_[0];
    for (auto& n : neighbors_) {
      if (n.ip.unspec() || (n.link == link.id6 && n.ip == ip)) {
        slot = &n;
        break;
      }
      if (n.learned < slot->learned) slot = &n;
    }
    *slot = {link.id6, io_.now_ms(), ip, mac};
  }

  int output(const Path& path, uint8_t proto, Bytes data) {
    Link& link = *path.link;
    if (path.local) return emit(path, link.mac, proto, kHop, data);
    if (path.dst.multicast())
      return emit(path, path.dst.ether_multicast(), proto, kHop, data);
    const Addr6 next = on_link(link, path.dst) ? path.dst : link.gateway6;
    for (const auto& n : neighbors_) {
      if (n.link == link.id6 && n.ip == next && io_.now_ms() - n.learned < 60000)
        return emit(path, n.mac, proto, kHop, data);
    }
    const Addr6 group = next.solicited_node();
    Path request{&link, path.ns, source(link, next), group, false};
    if (int rc = neighbor_message(request, group.ether_multicast(), next, kNs))
      return rc;
    return -EAGAIN;
  }

  int emit(const Path& path, Mac mac, uint8_t proto, uint8_t hop, Bytes data) {
    if (proto == kIpProtoUdp) {
      if (int rc = io_.accept_udp(*path.link, path.local)) return rc;
    }
    std::array<uint8_t, kMaxFrame> frame{};
    FrameBuf b{frame};
    b.mac(0, mac);
    b.mac(6, path.link->mac);
    b.be16(12, kEthType);
    b.u8(14, 0x60);
    b.u8(21, hop);
    b.addr6(22, path.src);
    b.addr6(38, path.dst);
    // Use the same MTU on lo, including locally queued datagrams.
    const bool fragment = data.size() > kMaxFrame - kHeader;
    const size_t extra = fragment ? kFragHeader : 0;
    b.u8(20, fragment ? kFragment : proto);
    if (fragment) {
      b.u8(kHeader, proto);
      b.be32(kHeader + 4, next_fragment_++);
    }
    size_t off = 0;
    do {
      const size_t remaining = data.size() - off;
      const bool more = fragment && remaining > kChunk;
      const size_t len = more ? kChunk : remaining;
      if (fragment) b.be16(kHeader + 2, static_cast<uint16_t>(off | (more ? 1 : 0)));
      b.be16(18, static_cast<uint16_t>(extra + len));
      b.copy(kHeader + extra, data.subspan(off, len));
      if (!b.ok()) return -EINVAL;
      const Bytes packet{frame.data(), kHeader + extra + len};
      if (int rc = io_.frame(*path.link, path.ns, packet, path.local)) return rc;
      off += len;
    } while (off < data.size());
    return 0;
  }

  int neighbor_message(const Path& path, Mac mac, const Addr6& target, uint8_t type) {
    std::array<uint8_t, 32> body{};
    FrameBuf b{body};
    b.u8(0, type);
    if (type == kNa) b.u8(4, path.dst.multicast() ? 0x20 : 0x60);
    b.addr6(8, target);
    b.u8(24, type == kNs ? 1 : 2);
    b.u8(25, 1);
    b.mac(26, path.link->mac);
    b.be16(2, Checksum::upper(path.src, path.dst, kIcmp, body));
    return emit(path, mac, kIcmp, kNdHop, body);
  }

  void discovery(Link& link, Mac mac, const Addr6& src, const Addr6& dst, Bytes body) {
    const uint8_t type = body[0];
    size_t off = type == kRa ? 16 : 24;
    if (link.lo() || body.size() < off) return;
    if (type == kRa && (!src.link_local() || (dst.multicast() && !dst.all_nodes())))
      return;
    const Addr6 target = type == kRa ? Addr6{} : Addr6::load(body, 8);
    if (type == kNs && (!owns(link, target) ||
        ((src.unspec() || dst.multicast()) && dst != target.solicited_node()))) return;
    if (type == kNa && (!unicast(target) || target.loopback() || src.unspec() ||
                        (dst.multicast() && (body[4] & 0x40)))) return;

    // Validate the entire option list before changing the cache or config.
    Addr6 addr = link.addr6;
    uint8_t prefix = link.prefix;
    Mac neighbor = mac;
    while (off < body.size()) {
      if (body.size() - off < 2) return;
      const size_t len = static_cast<size_t>(body[off + 1]) * 8;
      if (!len || len > body.size() - off) return;
      const uint8_t option = body[off];
      if (option == (type == kNa ? 2 : 1)) {
        if (len != 8 || src.unspec()) return;
        neighbor = Mac::load(body, off + 2);
      } else if (type == kRa && option == 3) {
        if (len != 32) return;
        const uint8_t bits = body[off + 2];
        if ((addr.unspec() || addr.link_local()) && (body[off + 3] & 0x40) &&
            bits && bits <= 64) {
          const Addr6 formed =
              link_local(link.mac).with_prefix(Addr6::load(body, off + 16), bits);
          if (unicast(formed) && !formed.link_local() && !formed.loopback()) {
            addr = formed;
            prefix = bits;
          }
        }
      }
      off += len;
    }
    if (type == kRa && (addr != link.addr6 || link.gateway6.unspec())) {
      link.addr6 = addr;
      link.prefix = prefix;
      if (link.gateway6.unspec()) link.gateway6 = src;
      io_.changed6(link);
    }
    // changed6() may have assigned a fresh IPv6 link ID.
    learn(link, src, type == kNa ? mac : neighbor);
    if (type == kNa) learn(link, target, neighbor);
    if (type != kNs) return;
    Addr6 reply = src;
    if (src.unspec()) {
      // Duplicate-address detection: advertise to all nodes, unsolicited.
      reply.bytes[0] = 0xff;
      reply.bytes[1] = 2;
      reply.bytes[15] = 1;
      mac = reply.ether_multicast();
    }
    Path path{&link, 0, target, reply, false};
    (void)neighbor_message(path, mac, target, kNa);
  }

  void upper(Link& link, uint64_t ns, Mac mac, const Addr6& src, const Addr6& dst,
             uint8_t proto, uint8_t hop, Bytes data, bool fragmented) {
    if (proto == kIcmp) {
      if (data.size() < 8 || data[1] || Checksum::upper(src, dst, kIcmp, data)) return;
      if (data[0] == kNs || data[0] == kNa || data[0] == kRa) {
        if (!fragmented && hop == kNdHop) discovery(link, mac, src, dst, data);
        return;
      }
      if (src.unspec() || dst.multicast()) return;
      learn(link, src, mac);
      if (data[0] == kEcho && data.size() <= kMaxFrame - kHeader) {
        std::array<uint8_t, kMaxFrame - kHeader> reply{};
        FrameBuf b{reply};
        b.copy(0, data);
        b.u8(0, kReply);
        b.be16(2, 0);
        const Bytes body{reply.data(), data.size()};
        b.be16(2, Checksum::upper(dst, src, kIcmp, body));
        Path path{&link, ns, dst, src, link.lo() || owns(link, src)};
        (void)emit(path, mac, kIcmp, kHop, body);
      } else if (data[0] == kReply) {
        const uint32_t token = FrameView{data}.be32(4);
        for (auto& p : probes_) {
          if (p.link == link.id6 && p.ns == ns && p.peer == src && p.local == dst &&
              p.token == token) {
            p = {};
            io_.pong(token, address(src));
            break;
          }
        }
      }
      return;
    }
    if (src.unspec()) return;
    if (proto == tcp_wire::kIpProtoTcp) {
      if (ns || dst.multicast() || data.size() < tcp_wire::kTcpHdr) return;
      const size_t header = (data[12] >> 4) * 4u;
      if (header < tcp_wire::kTcpHdr || header > data.size()) return;
    } else if (proto != kIpProtoUdp || data.size() < DAVEOS_UDP_HEADER) {
      return;
    }
    learn(link, src, mac);
    io_.deliver(link, ns, address(src), address(dst), proto, data);
  }

  void reassemble(Link& link, uint64_t ns, Mac mac, const Addr6& src,
                  const Addr6& dst, uint8_t hop, Bytes data) {
    if (data.size() <= kFragHeader) return;
    FrameView v{data};
    const uint8_t proto = v.u8(0);
    if (proto != kIpProtoUdp && proto != kIcmp &&
        (proto != tcp_wire::kIpProtoTcp || ns)) return;
    const uint16_t word = v.be16(2);
    const uint32_t id = v.be32(4);
    const size_t off = word & 0xfff8u;
    const bool more = word & 1;
    const Bytes piece = data.subspan(kFragHeader);
    const size_t end = off + piece.size();
    if ((more && (end % 8)) || end > kMaxPayload) return;
    if (!off && !more) {
      upper(link, ns, mac, src, dst, proto, hop, piece, true);
      return;
    }

    const uint64_t now = io_.now_ms();
    Assembly* slot = nullptr;
    Assembly* oldest = &assemblies_[0];
    for (auto& a : assemblies_) {
      if (a.received && now - a.started >= 60000) a.received = 0;
      if (!a.received) {
        oldest = &a;
      } else if (a.link == link.id6 && a.ns == ns && a.id == id &&
                 a.src == src && a.dst == dst) {
        slot = &a;
        break;
      } else if (oldest->received && a.started < oldest->started) {
        oldest = &a;
      }
    }
    if (!slot) {
      slot = oldest;
      slot->link = link.id6;
      slot->ns = ns;
      slot->started = now;
      slot->src = src;
      slot->dst = dst;
      slot->id = id;
      slot->proto = proto;
      slot->received = slot->end = slot->total = 0;
      std::memset(slot->have, 0, sizeof(slot->have));
    }
    // Reject conflicting final lengths, inconsistent headers and any overlap.
    // The byte count then proves completeness without rescanning a datagram.
    if (slot->proto != proto || (slot->total && end > slot->total) ||
        (!more && (slot->total || slot->end > end))) {
      slot->received = 0;
      return;
    }
    for (size_t i = off / 8; i < (end + 7) / 8; ++i) {
      if (slot->have[i]) {
        slot->received = 0;
        return;
      }
      slot->have[i] = 1;
    }
    std::memcpy(slot->data + off, piece.data(), piece.size());
    if (end > slot->end) slot->end = end;
    if (!more) slot->total = end;
    slot->received += piece.size();
    if (slot->received != slot->total) return;
    upper(link, ns, mac, src, dst, proto, hop, {slot->data, slot->total}, true);
    slot->received = 0;
  }
};

}  // namespace netd
