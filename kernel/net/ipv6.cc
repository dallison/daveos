#include "ipv6.h"

#include "inet.h"
#include "irqsave.h"
#include "net_addr.h"
#include "ns.h"
#include "packet.h"
#include "sched.h"
#if DAVEOS_CONFIG_SVC_TCP
#include "dev/service_tcp.h"
#else
#include "tcp.h"
#endif
#include "timer.h"
#include "udp.h"

#include <array>
#include <cstring>

namespace {

constexpr size_t kEthHdr = 14;
constexpr size_t kIp6Hdr = 40;
constexpr size_t kMaxFrame = 1514;
constexpr size_t kMaxIfaces = 32;
constexpr size_t kNdEntries = 64;
constexpr size_t kAddrsPerIface = 4;
constexpr uint8_t kProtoTcp = 6;
constexpr uint8_t kProtoUdp = 17;
constexpr uint8_t kProtoIcmp6 = 58;
constexpr uint8_t kIcmpEcho = 128;
constexpr uint8_t kIcmpEchoReply = 129;
constexpr uint8_t kIcmpRa = 134;
constexpr uint8_t kIcmpNs = 135;
constexpr uint8_t kIcmpNa = 136;
constexpr uint8_t kHopDefault = 64;
constexpr uint8_t kHopNdp = 255;
constexpr size_t kIpv6Mtu = 1500;
constexpr size_t kFragHdr = 8;
/* Largest multiple of 8 that fits in one fragment (MTU - IP - frag header). */
constexpr size_t kFragChunk = ((kIpv6Mtu - kIp6Hdr - kFragHdr) / 8) * 8;
constexpr size_t kReasmMax = 65535;
constexpr int kReasmSlots = 2;

bool named(NetDevice const* dev, char const* name) {
  return dev != nullptr && dev->name() != nullptr &&
         std::strcmp(dev->name(), name) == 0;
}

#if DAVEOS_CONFIG_SVC_TCP
bool unicast(const Addr6& addr) {
  return !addr.unspec() && !addr.multicast() && !addr.v4_mapped();
}
#endif

Mac mac_of(NetDevice const& dev) {
  Mac m{};
  dev.mac(m.bytes.data());
  return m;
}

struct AddrSlot {
  Addr6 addr;
  uint8_t prefix;
  bool valid;
};

struct Iface {
  NetDevice* dev;
  AddrSlot addrs[kAddrsPerIface];
  Addr6 gateway;
  bool has_gateway;

  bool lo() const { return named(dev, "lo"); }
};

struct NdEntry {
  Addr6 ip;
  Mac mac;
  bool valid;
};

/* Trivial so BSS zeroes it. Global constructors do not run. */
struct Reasm {
  bool used;
  Addr6 src;
  Addr6 dst;
  uint32_t id;
  uint8_t proto;
  uint8_t data[kReasmMax];
  uint8_t have[kReasmMax];
  uint32_t total;
  bool saw_last;
};

Reasm g_reasm[kReasmSlots];
uint32_t g_frag_id = 1;
uint16_t g_ping_id = 1;
uint16_t g_ping_seq = 0;

class Stack {
 public:
  void input(NetDevice* dev, Mac const& src_mac, std::span<const uint8_t> packet);
  [[nodiscard]] bool choose_source(Addr6 const& dst, Addr6& src_out);
#if DAVEOS_CONFIG_SVC_TCP
  bool tcp_route(const Addr6& dst, Addr6& src, bool& local);
#endif
  [[nodiscard]] KStatus send(Addr6 const* src_in, Addr6 const& dst, uint8_t proto,
                             std::span<const uint8_t> payload);
  [[nodiscard]] KStatus ping(Addr6 const& dst, uint32_t timeout_ms);
  [[nodiscard]] KStatus set_ifconfig(char const* ifname, Ipv6::IfConfig const& cfg);
  [[nodiscard]] KStatus get_ifconfig(char const* ifname, Ipv6::IfConfig* out);
  void device_removed(NetDevice* dev);

 private:
  Iface* find(NetDevice* dev);
  Iface* find(char const* name);
  Iface* ensure(NetDevice* dev);
  void ensure_link_local(Iface* iface);
  AddrSlot* find_slot(Iface* iface, Addr6 const& addr) const;
  AddrSlot* add_slot(Iface* iface, Addr6 const& addr, uint8_t prefix);
  AddrSlot* global_slot(Iface* iface);
  AddrSlot* link_slot(Iface* iface);
  AddrSlot* preferred(Iface* iface);
  bool owns(Iface* iface, Addr6 const& addr) const;
  bool for_us(Iface* iface, Addr6 const& dst) const;
  bool on_link(Iface const* iface, Addr6 const& dst) const;
  Iface* pick(Addr6 const& dst);
  Addr6 const* select_src(Iface* iface, Addr6 const& dst);
  void learn(Addr6 const& ip, Mac const& mac);
  bool lookup(Addr6 const& ip, Mac& mac) const;
  [[nodiscard]] KStatus transmit(NetDevice* dev, std::span<const uint8_t> frame);
  [[nodiscard]] KStatus send_on(Iface* iface, Mac const& dst_mac, Addr6 const& src,
                                Addr6 const& dst, uint8_t proto, uint8_t hop,
                                std::span<const uint8_t> payload, bool local);
  [[nodiscard]] KStatus send_fragments(Iface* iface, Mac const& dst_mac,
                                       Addr6 const& src, Addr6 const& dst,
                                       uint8_t proto, uint8_t hop,
                                       std::span<const uint8_t> payload, bool local);
  [[nodiscard]] KStatus send_ns(Iface* iface, Addr6 const& target);
  bool resolve(Iface* iface, Addr6 const& next, Mac& mac, uint32_t timeout_ms);
  void send_na(Iface* iface, Addr6 const& dst_ip, Mac const& dst_mac,
               Addr6 const& target);
  void apply_prefix(Iface* iface, Addr6 const& prefix, uint8_t len);
  void handle_ra(Iface* iface, Addr6 const& src_ip, std::span<const uint8_t> icmp);
  void handle_icmp(Iface* iface, Mac const& src_mac, Addr6 const& src,
                   Addr6 const& dst, std::span<const uint8_t> icmp);
  void deliver_upper(Iface* iface, Mac const& src_mac, Addr6 const& src,
                     Addr6 const& dst, uint8_t next, uint8_t hop,
                     std::span<const uint8_t> rest);
  void reassemble(Iface* iface, Mac const& src_mac, Addr6 const& src,
                  Addr6 const& dst, uint8_t hop, std::span<const uint8_t> rest);
  void handle_packet(Iface* iface, Mac const& src_mac,
                     std::span<const uint8_t> packet);

  std::array<Iface, kMaxIfaces> ifaces_{};
  std::array<NdEntry, kNdEntries> nd_{};
  Addr6 ping_dst_{};
  bool ping_waiting_ = false;
  bool ping_got_reply_ = false;
};

Stack g_v6;

Iface* Stack::find(NetDevice* dev) {
  for (Iface& i : ifaces_) {
    if (i.dev == dev) {
      return &i;
    }
  }
  return nullptr;
}

Iface* Stack::find(char const* name) {
  if (name == nullptr) {
    return nullptr;
  }
  for (Iface& i : ifaces_) {
    if (i.dev != nullptr && i.dev->name() != nullptr &&
        std::strcmp(i.dev->name(), name) == 0) {
      return &i;
    }
  }
  return nullptr;
}

AddrSlot* Stack::find_slot(Iface* iface, Addr6 const& addr) const {
  if (iface == nullptr) {
    return nullptr;
  }
  for (AddrSlot& s : iface->addrs) {
    if (s.valid && s.addr == addr) {
      return &s;
    }
  }
  return nullptr;
}

AddrSlot* Stack::add_slot(Iface* iface, Addr6 const& addr, uint8_t prefix) {
  if (iface == nullptr || addr.unspec()) {
    return nullptr;
  }
  if (AddrSlot* existing = find_slot(iface, addr); existing != nullptr) {
    existing->prefix = prefix;
    return existing;
  }
  for (AddrSlot& s : iface->addrs) {
    if (!s.valid) {
      s.addr = addr;
      s.prefix = prefix;
      s.valid = true;
      return &s;
    }
  }
  return nullptr;
}

void Stack::learn(Addr6 const& ip, Mac const& mac) {
  if (ip.unspec() || ip.multicast()) {
    return;
  }
  for (NdEntry& e : nd_) {
    if (e.valid && e.ip == ip) {
      e.mac = mac;
      return;
    }
  }
  for (NdEntry& e : nd_) {
    if (!e.valid) {
      e.ip = ip;
      e.mac = mac;
      e.valid = true;
      return;
    }
  }
  nd_[0].ip = ip;
  nd_[0].mac = mac;
  nd_[0].valid = true;
}

bool Stack::lookup(Addr6 const& ip, Mac& mac) const {
  for (NdEntry const& e : nd_) {
    if (e.valid && e.ip == ip) {
      mac = e.mac;
      return true;
    }
  }
  return false;
}

void Stack::ensure_link_local(Iface* iface) {
  if (iface == nullptr || iface->dev == nullptr || iface->lo()) {
    return;
  }
  for (AddrSlot const& s : iface->addrs) {
    if (s.valid && s.addr.link_local()) {
      return;
    }
  }
  Mac const mac = mac_of(*iface->dev);
  Addr6 const addr = Addr6::link_local_from(mac);
  (void)add_slot(iface, addr, 64);
  learn(addr, mac);
}

Iface* Stack::ensure(NetDevice* dev) {
  if (dev == nullptr) {
    return nullptr;
  }
  if (Iface* existing = find(dev); existing != nullptr) {
    ensure_link_local(existing);
    return existing;
  }
  for (Iface& i : ifaces_) {
    if (i.dev == nullptr) {
      i.dev = dev;
      i = Iface{};
      i.dev = dev;
      ensure_link_local(&i);
      return &i;
    }
  }
  return nullptr;
}

void Stack::device_removed(NetDevice* dev) {
  if (dev == nullptr) {
    return;
  }
  IrqSave lock;
  for (Iface& i : ifaces_) {
    if (i.dev == dev) {
      i.dev = nullptr;
      std::memset(i.addrs, 0, sizeof(i.addrs));
      i.gateway = {};
      i.has_gateway = false;
    }
  }
}

AddrSlot* Stack::global_slot(Iface* iface) {
  if (iface == nullptr) {
    return nullptr;
  }
  for (AddrSlot& s : iface->addrs) {
    if (s.valid && !s.addr.link_local() && !s.addr.loopback()) {
      return &s;
    }
  }
  return nullptr;
}

AddrSlot* Stack::link_slot(Iface* iface) {
  if (iface == nullptr) {
    return nullptr;
  }
  for (AddrSlot& s : iface->addrs) {
    if (s.valid && s.addr.link_local()) {
      return &s;
    }
  }
  return nullptr;
}

bool Stack::owns(Iface* iface, Addr6 const& addr) const {
  return find_slot(iface, addr) != nullptr;
}

bool Stack::for_us(Iface* iface, Addr6 const& dst) const {
  if (iface == nullptr) {
    return false;
  }
  if (owns(iface, dst)) {
    return true;
  }
  /* All-nodes and our solicited-node multicast. */
  if (dst.bytes[0] == 0xff && dst.bytes[1] == 0x02) {
    if (dst.all_nodes()) {
      return true;
    }
    if (dst.bytes[11] == 0x01 && dst.bytes[12] == 0xff) {
      for (AddrSlot const& s : iface->addrs) {
        if (s.valid && s.addr.bytes[13] == dst.bytes[13] &&
            s.addr.bytes[14] == dst.bytes[14] &&
            s.addr.bytes[15] == dst.bytes[15]) {
          return true;
        }
      }
    }
  }
  return false;
}

Iface* Stack::pick(Addr6 const& dst) {
  if (dst.loopback()) {
    for (Iface& i : ifaces_) {
      if (i.lo() && find_slot(&i, dst) != nullptr) {
        return &i;
      }
    }
  }
  for (Iface& i : ifaces_) {
    if (i.dev != nullptr && owns(&i, dst)) {
      return &i;
    }
  }
  if (dst.link_local() || dst.multicast()) {
    for (Iface& i : ifaces_) {
      if (i.dev != nullptr && !i.lo() && link_slot(&i) != nullptr) {
        return &i;
      }
    }
  }
  for (Iface& i : ifaces_) {
    if (i.dev == nullptr) {
      continue;
    }
    for (AddrSlot const& s : i.addrs) {
      if (s.valid && !s.addr.link_local() && dst.prefix_eq(s.addr, s.prefix)) {
        return &i;
      }
    }
  }
  for (Iface& i : ifaces_) {
    if (i.dev != nullptr && !i.lo() && i.has_gateway) {
      return &i;
    }
  }
  return nullptr;
}

Addr6 const* Stack::select_src(Iface* iface, Addr6 const& dst) {
  if (iface == nullptr) {
    return nullptr;
  }
  if (dst.loopback()) {
    for (AddrSlot const& s : iface->addrs) {
      if (s.valid && s.addr.loopback()) {
        return &s.addr;
      }
    }
  }
  if (dst.link_local() || (dst.multicast() && dst.bytes[1] == 0x02)) {
    if (AddrSlot* s = link_slot(iface); s != nullptr) {
      return &s->addr;
    }
  }
  if (AddrSlot* g = global_slot(iface); g != nullptr) {
    return &g->addr;
  }
  if (AddrSlot* s = link_slot(iface); s != nullptr) {
    return &s->addr;
  }
  for (AddrSlot const& s : iface->addrs) {
    if (s.valid) {
      return &s.addr;
    }
  }
  return nullptr;
}

bool Stack::on_link(Iface const* iface, Addr6 const& dst) const {
  if (dst.link_local()) {
    return true;
  }
  if (iface == nullptr) {
    return false;
  }
  for (AddrSlot const& s : iface->addrs) {
    if (s.valid && dst.prefix_eq(s.addr, s.prefix)) {
      return true;
    }
  }
  return false;
}

KStatus Stack::transmit(NetDevice* dev, std::span<const uint8_t> frame) {
  if (dev == nullptr) {
    return kerr(KError::Inval);
  }
  Packet::note(dev, frame, true);
  return dev->transmit(frame);
}

KStatus Stack::send_fragments(Iface* iface, Mac const& dst_mac, Addr6 const& src,
                              Addr6 const& dst, uint8_t proto, uint8_t hop,
                              std::span<const uint8_t> payload, bool local) {
  uint32_t const id = g_frag_id++;
  if (g_frag_id == 0) {
    g_frag_id = 1;
  }
  size_t off = 0;
  while (off < payload.size()) {
    size_t chunk = payload.size() - off;
    bool more = false;
    if (chunk > kFragChunk) {
      chunk = kFragChunk;
      more = true;
    }
    std::array<uint8_t, kFragHdr + kFragChunk> frag{};
    FrameBuf b{frag};
    b.u8(0, proto);
    b.u8(1, 0);
    uint16_t const word =
        static_cast<uint16_t>(((off / 8) << 3) | (more ? 1u : 0u));
    b.be16(2, word);
    b.be32(4, id);
    if (chunk > 0) {
      b.copy(kFragHdr, payload.subspan(off, chunk));
    }
    if (!b.ok()) {
      return kerr(KError::Inval);
    }
    if (auto st = send_on(iface, dst_mac, src, dst, 44, hop,
                          {frag.data(), kFragHdr + chunk}, local);
        !st) {
      return st;
    }
    off += chunk;
  }
  return kok();
}

KStatus Stack::send_on(Iface* iface, Mac const& dst_mac, Addr6 const& src,
                       Addr6 const& dst, uint8_t proto, uint8_t hop,
                       std::span<const uint8_t> payload, bool local) {
  if (iface == nullptr || iface->dev == nullptr) {
    return kerr(KError::Inval);
  }
  /* The MTU is 1500 on every interface, including lo, so a loopback
   * datagram exercises reassembly. */
  if (proto != 44 && kIp6Hdr + payload.size() > kIpv6Mtu) {
    return send_fragments(iface, dst_mac, src, dst, proto, hop, payload, local);
  }
  if (kEthHdr + kIp6Hdr + payload.size() > kMaxFrame) {
    return kerr(KError::Inval);
  }
  std::array<uint8_t, kMaxFrame> frame{};
  size_t const frame_len = kEthHdr + kIp6Hdr + payload.size();
  FrameBuf b{std::span<uint8_t>{frame.data(), frame_len}};
  b.mac(0, dst_mac);
  b.mac(6, mac_of(*iface->dev));
  b.be16(12, Ipv6::kEthIpv6);
  b.u8(kEthHdr + 0, 0x60);
  b.be16(kEthHdr + 4, static_cast<uint16_t>(payload.size()));
  b.u8(kEthHdr + 6, proto);
  b.u8(kEthHdr + 7, hop);
  b.addr6(kEthHdr + 8, src);
  b.addr6(kEthHdr + 24, dst);
  b.copy(kEthHdr + kIp6Hdr, payload);
  if (!b.ok()) {
    return kerr(KError::Inval);
  }
  if (local || iface->lo() || owns(iface, dst)) {
    Ns::RxNetGuard rx(Ns::loopback_net());
    Packet::note(iface->dev, {frame.data(), frame_len}, true);
    handle_packet(iface, mac_of(*iface->dev),
                  {frame.data() + kEthHdr, kIp6Hdr + payload.size()});
    Packet::note(iface->dev, {frame.data(), frame_len}, false);
    return kok();
  }
  return transmit(iface->dev, {frame.data(), frame_len});
}

KStatus Stack::send_ns(Iface* iface, Addr6 const& target) {
  if (iface == nullptr || iface->dev == nullptr) {
    return kerr(KError::Inval);
  }
  Addr6 const* src = nullptr;
  if (target.link_local()) {
    if (AddrSlot* s = link_slot(iface); s != nullptr) {
      src = &s->addr;
    }
  }
  if (src == nullptr) {
    src = select_src(iface, target);
  }
  if (src == nullptr) {
    return kerr(KError::Inval);
  }
  Addr6 const dst = target.solicited_node();
  std::array<uint8_t, 32> body{};
  FrameBuf b{body};
  b.u8(0, kIcmpNs);
  b.addr6(8, target);
  b.u8(24, 1); /* source link-layer option */
  b.u8(25, 1);
  b.mac(26, mac_of(*iface->dev));
  b.be16(2, 0);
  b.be16(2, Checksum::upper(*src, dst, kProtoIcmp6, body));
  if (!b.ok()) {
    return kerr(KError::Inval);
  }
  return send_on(iface, dst.ether_multicast(), *src, dst, kProtoIcmp6, kHopNdp,
                 body, false);
}

bool Stack::resolve(Iface* iface, Addr6 const& next, Mac& mac,
                    uint32_t timeout_ms) {
  if (lookup(next, mac)) {
    return true;
  }
  (void)send_ns(iface, next);
  if (timeout_ms == 0) {
    return lookup(next, mac);
  }
  uint64_t const deadline =
      timer.monotonic_ns() + static_cast<uint64_t>(timeout_ms) * 1000000ull;
  while (timer.monotonic_ns() < deadline) {
    if (lookup(next, mac)) {
      return true;
    }
    scheduler.delay(1);
    (void)send_ns(iface, next);
  }
  return lookup(next, mac);
}

void Stack::send_na(Iface* iface, Addr6 const& dst_ip, Mac const& dst_mac,
                    Addr6 const& target) {
  if (iface == nullptr || iface->dev == nullptr) {
    return;
  }
  std::array<uint8_t, 32> body{};
  FrameBuf b{body};
  b.u8(0, kIcmpNa);
  b.u8(4, 0x60); /* solicited + override */
  b.addr6(8, target);
  b.u8(24, 2); /* target link-layer option */
  b.u8(25, 1);
  b.mac(26, mac_of(*iface->dev));
  b.be16(2, 0);
  b.be16(2, Checksum::upper(target, dst_ip, kProtoIcmp6, body));
  if (!b.ok()) {
    return;
  }
  (void)send_on(iface, dst_mac, target, dst_ip, kProtoIcmp6, kHopNdp, body, false);
}

void Stack::apply_prefix(Iface* iface, Addr6 const& prefix, uint8_t len) {
  if (iface == nullptr || iface->dev == nullptr || iface->lo() || len == 0 ||
      len > 64) {
    return;
  }
  if (global_slot(iface) != nullptr) {
    return;
  }
  Mac const mac = mac_of(*iface->dev);
  Addr6 const addr = Addr6::link_local_from(mac).with_prefix(prefix, len);
  if (add_slot(iface, addr, len) != nullptr) {
    learn(addr, mac);
  }
}

void Stack::handle_ra(Iface* iface, Addr6 const& src_ip,
                      std::span<const uint8_t> icmp) {
  if (icmp.size() < 16 || iface->lo()) {
    return;
  }
  if (src_ip.link_local() && !iface->has_gateway) {
    iface->gateway = src_ip;
    iface->has_gateway = true;
  }
  size_t off = 16;
  while (off + 2 <= icmp.size()) {
    uint8_t const type = icmp[off];
    size_t const opt_len = static_cast<size_t>(icmp[off + 1]) * 8u;
    if (opt_len < 8 || off + opt_len > icmp.size()) {
      return;
    }
    if (type == 3 && opt_len >= 32) {
      uint8_t const plen = icmp[off + 2];
      uint8_t const flags = icmp[off + 3];
      /* Autonomous flag: form an address. */
      if ((flags & 0x40) != 0) {
        apply_prefix(iface, Addr6::load(icmp, off + 16), plen);
      }
    }
    off += opt_len;
  }
}

void Stack::handle_icmp(Iface* iface, Mac const& src_mac, Addr6 const& src,
                        Addr6 const& dst, std::span<const uint8_t> icmp) {
  if (icmp.size() < 4) {
    return;
  }
  FrameView hdr{icmp};
  uint16_t const saved = hdr.be16(2);
  if (!hdr.ok()) {
    return;
  }
  std::array<uint8_t, 1500> tmp{};
  if (icmp.size() > tmp.size()) {
    return;
  }
  FrameBuf copy{std::span<uint8_t>{tmp.data(), icmp.size()}};
  copy.copy(0, icmp.first(icmp.size()));
  copy.be16(2, 0);
  if (!copy.ok()) {
    return;
  }
  uint16_t const sum = Checksum::upper(
      src, dst, kProtoIcmp6, {tmp.data(), icmp.size()});
  if (sum != saved && !(sum == 0 && saved == 0xffff)) {
    return;
  }
  uint8_t const type = icmp[0];
  if (type == kIcmpEcho && for_us(iface, dst) && !dst.multicast()) {
    if (kIp6Hdr + icmp.size() > 1500) {
      return;
    }
    FrameBuf reply{std::span<uint8_t>{tmp.data(), icmp.size()}};
    reply.copy(0, icmp.first(icmp.size()));
    reply.u8(0, kIcmpEchoReply);
    reply.be16(2, 0);
    reply.be16(2, Checksum::upper(dst, src, kProtoIcmp6,
                                  {tmp.data(), icmp.size()}));
    if (!reply.ok()) {
      return;
    }
    Addr6 reply_src = dst;
    if (!owns(iface, dst)) {
      Addr6 const* picked = select_src(iface, src);
      if (picked == nullptr) {
        return;
      }
      reply_src = *picked;
    }
    bool const reply_local = src.loopback() || owns(iface, src) || iface->lo();
    (void)send_on(iface, src_mac, reply_src, src, kProtoIcmp6, kHopDefault,
                  {tmp.data(), icmp.size()}, reply_local);
    return;
  }
  if (type == kIcmpEchoReply && ping_waiting_ && src == ping_dst_ &&
      icmp.size() >= 8 && hdr.be16(4) == g_ping_id && hdr.be16(6) == g_ping_seq) {
    ping_got_reply_ = true;
    return;
  }
  if (type == kIcmpNs && icmp.size() >= 24 && for_us(iface, dst)) {
    FrameView ns{icmp};
    Addr6 const target = ns.addr6(8);
    if (ns.ok() && owns(iface, target)) {
      send_na(iface, src, src_mac, target);
    }
    return;
  }
  if (type == kIcmpNa && icmp.size() >= 24) {
    FrameView na{icmp};
    Addr6 const target = na.addr6(8);
    if (!na.ok()) {
      return;
    }
    learn(target, src_mac);
    if (icmp.size() >= 32 && icmp[24] == 2 && icmp[25] == 1) {
      learn(target, Mac::load(icmp, 26));
    }
    return;
  }
  if (type == kIcmpRa) {
    handle_ra(iface, src, icmp);
  }
}

void Stack::deliver_upper(Iface* iface, Mac const& src_mac, Addr6 const& src,
                          Addr6 const& dst, uint8_t next, uint8_t hop,
                          std::span<const uint8_t> rest) {
  bool const mine = for_us(iface, dst);
  if (!mine && !dst.multicast()) {
    return;
  }
  if (next == kProtoIcmp6) {
    if (hop != kHopNdp) {
      uint8_t const t = rest.empty() ? 0 : rest[0];
      if (t == kIcmpNs || t == kIcmpNa || t == kIcmpRa) {
        return;
      }
    }
    handle_icmp(iface, src_mac, src, dst, rest);
  } else if (next == kProtoUdp && mine && rest.size() >= 8) {
    Udp::input6(src.bytes.data(), dst.bytes.data(), rest, iface->dev);
  } else if (next == kProtoTcp && mine && rest.size() >= 20) {
#if DAVEOS_CONFIG_SVC_TCP
    if (unicast(src) && unicast(dst) &&
        (iface->lo() || (!src.loopback() && !dst.loopback()))) {
      DaveosTcpPacket packet{};
      packet.family = DAVEOS_AF_INET6;
      src.store(packet.src6);
      dst.store(packet.dst6);
      service_tcp_input(packet, rest);
    }
#else
    Tcp::input6(src.bytes.data(), dst.bytes.data(), rest);
#endif
  }
}

void Stack::reassemble(Iface* iface, Mac const& src_mac, Addr6 const& src,
                       Addr6 const& dst, uint8_t hop,
                       std::span<const uint8_t> rest) {
  if (rest.size() < kFragHdr) {
    return;
  }
  FrameView v{rest};
  uint8_t const proto = v.u8(0);
#if DAVEOS_CONFIG_SVC_TCP
  if (proto == kProtoTcp && Ns::rx_net() != Ns::init_net()) {
    return;
  }
#endif
  uint16_t const word = v.be16(2);
  uint32_t const id = v.be32(4);
  if (!v.ok()) {
    return;
  }
  size_t const off = static_cast<size_t>(word >> 3) * 8u;
  bool const more = (word & 1u) != 0;
  auto piece = rest.subspan(kFragHdr);
  if (more && (piece.size() % 8u) != 0) {
    return;
  }
  if (off + piece.size() > kReasmMax) {
    return;
  }
  Reasm* slot = nullptr;
  for (Reasm& s : g_reasm) {
    if (s.used && s.id == id && s.src == src && s.dst == dst) {
      slot = &s;
      break;
    }
  }
  if (slot == nullptr) {
    for (Reasm& s : g_reasm) {
      if (!s.used) {
        slot = &s;
        break;
      }
    }
  }
  if (slot == nullptr) {
    /* A stuck fragment must not block the next datagram. */
    slot = &g_reasm[0];
    std::memset(slot, 0, sizeof(*slot));
  }
  if (!slot->used) {
    slot->used = true;
    slot->src = src;
    slot->dst = dst;
    slot->id = id;
    slot->proto = proto;
  } else if (slot->proto != proto) {
    return;
  }
  if (piece.size() > 0) {
    FrameBuf data{std::span<uint8_t>{slot->data, kReasmMax}};
    data.copy(off, piece);
    if (!data.ok()) {
      return;
    }
    for (size_t i = 0; i < piece.size(); i++) {
      slot->have[off + i] = 1;
    }
  }
  if (!more) {
    if (slot->saw_last && slot->total != off + piece.size()) {
      std::memset(slot, 0, sizeof(*slot));
      return;
    }
    slot->saw_last = true;
    slot->total = static_cast<uint32_t>(off + piece.size());
  }
  if (!slot->saw_last) {
    return;
  }
  for (uint32_t i = 0; i < slot->total; i++) {
    if (slot->have[i] == 0) {
      return;
    }
  }
  Addr6 const src_copy = slot->src;
  Addr6 const dst_copy = slot->dst;
  uint8_t const done_proto = slot->proto;
  uint32_t const total = slot->total;
  deliver_upper(iface, src_mac, src_copy, dst_copy, done_proto, hop,
                {slot->data, total});
  std::memset(slot, 0, sizeof(*slot));
}

void Stack::handle_packet(Iface* iface, Mac const& src_mac,
                          std::span<const uint8_t> packet) {
  if (iface == nullptr || packet.size() < kIp6Hdr) {
    return;
  }
  FrameView v{packet};
  if ((v.u8(0) >> 4) != 6) {
    return;
  }
  uint16_t const plen = v.be16(4);
  if (!v.ok() || kIp6Hdr + static_cast<size_t>(plen) > packet.size()) {
    return;
  }
  uint8_t next = v.u8(6);
  uint8_t const hop = v.u8(7);
  Addr6 const src = v.addr6(8);
  Addr6 const dst = v.addr6(24);
  if (!v.ok()) {
    return;
  }
  auto rest = packet.subspan(kIp6Hdr, plen);
  if (!src.multicast()) {
    learn(src, src_mac);
  }
  if (next == 0 || next == 43 || next == 60) {
    if (rest.size() < 2) {
      return;
    }
    size_t const ext = (static_cast<size_t>(rest[1]) + 1u) * 8u;
    if (rest.size() < ext) {
      return;
    }
    next = rest[0];
    rest = rest.subspan(ext);
  }
  if (next == 44) {
    if (!for_us(iface, dst) || dst.multicast()) {
      return;
    }
    reassemble(iface, src_mac, src, dst, hop, rest);
    return;
  }
  deliver_upper(iface, src_mac, src, dst, next, hop, rest);
}

AddrSlot* Stack::preferred(Iface* iface) {
  if (iface == nullptr) {
    return nullptr;
  }
  if (AddrSlot* g = global_slot(iface); g != nullptr) {
    return g;
  }
  for (AddrSlot& s : iface->addrs) {
    if (s.valid && s.addr.loopback()) {
      return &s;
    }
  }
  return link_slot(iface);
}

void Stack::input(NetDevice* dev, Mac const& src_mac,
                  std::span<const uint8_t> packet) {
  Iface* iface = ensure(dev);
  if (iface == nullptr) {
    return;
  }
  handle_packet(iface, src_mac, packet);
}

bool Stack::choose_source(Addr6 const& dst, Addr6& src_out) {
  Iface* iface = pick(dst);
  Addr6 const* src = select_src(iface, dst);
  if (src == nullptr) {
    return false;
  }
  src_out = *src;
  return true;
}

#if DAVEOS_CONFIG_SVC_TCP
bool Stack::tcp_route(const Addr6& dst, Addr6& src, bool& local) {
  if (!unicast(dst)) return false;
  Iface* out = pick(dst);
  if (!out) return false;
  local = owns(out, dst);
  if (dst.loopback() && (!local || !out->lo())) return false;
  if (src.unspec()) {
    const Addr6* chosen = select_src(out, dst);
    if (!chosen) return false;
    src = *chosen;
  }
  if (!unicast(src)) return false;
  if (local) return owns(pick(src), src);
  return !out->lo() && !src.loopback() && owns(out, src) &&
         (on_link(out, dst) || out->has_gateway);
}
#endif

KStatus Stack::send(Addr6 const* src_in, Addr6 const& dst, uint8_t proto,
                    std::span<const uint8_t> payload) {
  Iface* iface = pick(dst);
  if (iface == nullptr || iface->dev == nullptr) {
    return kerr(KError::Inval);
  }
  Addr6 src{};
  if (src_in == nullptr || src_in->unspec()) {
    Addr6 const* picked = select_src(iface, dst);
    if (picked == nullptr) {
      return kerr(KError::Inval);
    }
    src = *picked;
  } else {
    src = *src_in;
  }
  bool const local = owns(iface, dst) || dst.loopback() || iface->lo();
  Mac dst_mac{};
  if (local) {
    dst_mac = mac_of(*iface->dev);
  } else if (dst.multicast()) {
    dst_mac = dst.ether_multicast();
  } else {
    Addr6 next = dst;
    if (!on_link(iface, dst)) {
      if (!iface->has_gateway) {
        return kerr(KError::Inval);
      }
      next = iface->gateway;
    }
    if (!lookup(next, dst_mac)) {
      (void)send_ns(iface, next);
      return kerr(KError::Again);
    }
  }
  return send_on(iface, dst_mac, src, dst, proto, kHopDefault, payload, local);
}

KStatus Stack::ping(Addr6 const& dst, uint32_t timeout_ms) {
  Iface* iface = pick(dst);
  if (iface == nullptr || iface->dev == nullptr) {
    return kerr(KError::Inval);
  }
  Addr6 const* src_p = select_src(iface, dst);
  if (src_p == nullptr) {
    return kerr(KError::Inval);
  }
  Addr6 const src = *src_p;
  bool const local = owns(iface, dst) || dst.loopback() || iface->lo();
  Mac dst_mac{};
  if (!local) {
    Addr6 next = dst;
    if (!on_link(iface, dst)) {
      if (!iface->has_gateway) {
        return kerr(KError::Inval);
      }
      next = iface->gateway;
    }
    if (!resolve(iface, next, dst_mac, timeout_ms > 0 ? timeout_ms : 1000u)) {
      return kerr(KError::Again);
    }
  } else {
    dst_mac = mac_of(*iface->dev);
  }

  std::array<uint8_t, 16> icmp{};
  FrameBuf b{icmp};
  b.u8(0, kIcmpEcho);
  g_ping_seq = static_cast<uint16_t>(g_ping_seq + 1);
  b.be16(4, g_ping_id);
  b.be16(6, g_ping_seq);
  for (size_t i = 8; i < icmp.size(); i++) {
    b.u8(i, static_cast<uint8_t>('a' + (i - 8)));
  }
  b.be16(2, 0);
  b.be16(2, Checksum::upper(src, dst, kProtoIcmp6, icmp));
  if (!b.ok()) {
    return kerr(KError::Inval);
  }

  {
    IrqSave lock;
    ping_dst_ = dst;
    ping_waiting_ = true;
    ping_got_reply_ = false;
  }
  if (auto st = send_on(iface, dst_mac, src, dst, kProtoIcmp6, kHopDefault, icmp,
                        local);
      !st) {
    ping_waiting_ = false;
    return st;
  }
  if (ping_got_reply_) {
    ping_waiting_ = false;
    return kok();
  }
  uint64_t const deadline =
      timer.monotonic_ns() + static_cast<uint64_t>(timeout_ms) * 1000000ull;
  while (timer.monotonic_ns() < deadline) {
    if (ping_got_reply_) {
      ping_waiting_ = false;
      return kok();
    }
    scheduler.delay(1);
  }
  ping_waiting_ = false;
  return kerr(KError::Again);
}

KStatus Stack::set_ifconfig(char const* ifname, Ipv6::IfConfig const& cfg) {
  NetDevice* dev = NetRegistry::find(ifname);
  if (dev == nullptr) {
    return kerr(KError::NotFound);
  }
  Iface* iface = ensure(dev);
  if (iface == nullptr) {
    return kerr(KError::Nomem);
  }
  Addr6 const addr = Addr6::load(cfg.addr);
  if (addr.unspec()) {
    return kerr(KError::Inval);
  }
  IrqSave lock;
  uint8_t prefix = cfg.prefix_len == 0 ? 64 : cfg.prefix_len;
  if (prefix > 128) {
    return kerr(KError::Inval);
  }
  if (addr.loopback()) {
    prefix = 128;
  }
  /* Replace the previous address of the same kind. */
  for (AddrSlot& s : iface->addrs) {
    if (!s.valid) {
      continue;
    }
    bool const same_kind = s.addr.link_local() == addr.link_local() &&
                           s.addr.loopback() == addr.loopback();
    if (same_kind && s.addr != addr) {
      s.valid = false;
    }
  }
  if (add_slot(iface, addr, prefix) == nullptr) {
    return kerr(KError::Nomem);
  }
  learn(addr, mac_of(*dev));
  if (cfg.has_gateway) {
    Addr6 const gw = Addr6::load(cfg.gateway);
    if (!gw.unspec()) {
      iface->gateway = gw;
      iface->has_gateway = true;
    }
  }
  return kok();
}

KStatus Stack::get_ifconfig(char const* ifname, Ipv6::IfConfig* out) {
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  Iface* iface = find(ifname);
  if (iface == nullptr) {
    NetDevice* dev = NetRegistry::find(ifname);
    if (dev == nullptr) {
      return kerr(KError::NotFound);
    }
    iface = ensure(dev);
    if (iface == nullptr) {
      return kerr(KError::Nomem);
    }
  }
  *out = {};
  AddrSlot* slot = preferred(iface);
  if (slot == nullptr) {
    return kok();
  }
  slot->addr.store(out->addr);
  out->prefix_len = slot->prefix;
  out->configured = true;
  if (iface->has_gateway) {
    iface->gateway.store(out->gateway);
    out->has_gateway = true;
  }
  return kok();
}

}  // namespace

namespace Ipv6 {

#if DAVEOS_CONFIG_SVC_TCP
bool tcp_route(const uint8_t dst[16], uint8_t src[16], bool& local) {
  Addr6 from = Addr6::load(src);
  if (!g_v6.tcp_route(Addr6::load(dst), from, local)) return false;
  from.store(src);
  return true;
}
#endif

uint16_t upper_checksum(uint8_t const src[16], uint8_t const dst[16],
                        uint8_t next, std::span<const uint8_t> data) {
  return Checksum::upper(Addr6::load(src), Addr6::load(dst), next, data);
}

void input(NetDevice* dev, uint8_t const src_mac[6],
           std::span<const uint8_t> packet) {
  g_v6.input(dev, Mac::load(src_mac), packet);
}

void device_removed(NetDevice* dev) { g_v6.device_removed(dev); }

bool choose_source(uint8_t const dst[16], uint8_t src_out[16]) {
  if (src_out == nullptr) {
    return false;
  }
  Addr6 src{};
  if (!g_v6.choose_source(Addr6::load(dst), src)) {
    return false;
  }
  src.store(src_out);
  return true;
}

KStatus send(uint8_t const src[16], uint8_t const dst[16], uint8_t proto,
             std::span<const uint8_t> payload) {
  if (dst == nullptr) {
    return kerr(KError::Inval);
  }
  Addr6 const dst_addr = Addr6::load(dst);
  if (src == nullptr) {
    return g_v6.send(nullptr, dst_addr, proto, payload);
  }
  Addr6 const src_addr = Addr6::load(src);
  return g_v6.send(&src_addr, dst_addr, proto, payload);
}

KStatus ping(uint8_t const dst[16], uint32_t timeout_ms) {
  if (dst == nullptr) {
    return kerr(KError::Inval);
  }
  return g_v6.ping(Addr6::load(dst), timeout_ms);
}

KStatus set_ifconfig(char const* ifname, IfConfig const& cfg) {
  return g_v6.set_ifconfig(ifname, cfg);
}

KStatus get_ifconfig(char const* ifname, IfConfig* out) {
  return g_v6.get_ifconfig(ifname, out);
}

KStatus configure_loopback() {
  IfConfig cfg{};
  Addr6::loopback_addr().store(cfg.addr);
  cfg.prefix_len = 128;
  cfg.configured = true;
  return set_ifconfig("lo", cfg);
}

}  // namespace Ipv6
