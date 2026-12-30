#include "ipv4.h"
#include "ipv6.h"

#include "irqsave.h"
#include "net_addr.h"
#include "ns.h"
#include "packet.h"
#if DAVEOS_CONFIG_SVC_TCP
#include "dev/service_tcp.h"
#include "inet.h"
#else
#include "tcp.h"
#endif
#include "thread.h"
#include "timer.h"
#include "udp.h"

#include <array>
#include <memory>
#include <new>
#include <cstring>

namespace {

constexpr size_t kEthHdr = 14;
constexpr size_t kArpSize = 28;
constexpr size_t kIpHdrMin = 20;
constexpr size_t kIcmpHdr = 8;
constexpr size_t kMaxFrame = 1514;
constexpr size_t kIpMtu = 1500;
constexpr size_t kFragChunk = ((kIpMtu - kIpHdrMin) / 8) * 8;
constexpr size_t kReasmMax = 65535;
constexpr int kReasmSlots = 4;
constexpr size_t kArpEntries = 256;
constexpr size_t kMaxIfaces = 32;

constexpr uint16_t kArpRequest = 1;
constexpr uint16_t kArpReply = 2;
constexpr uint8_t kIpProtoIcmp = 1;
constexpr uint8_t kIpProtoTcp = 6;
constexpr uint8_t kIpProtoUdp = 17;
constexpr uint8_t kIcmpEcho = 8;
constexpr uint8_t kIcmpEchoReply = 0;

bool named(NetDevice const* dev, char const* name) {
  return dev != nullptr && dev->name() != nullptr &&
         std::strcmp(dev->name(), name) == 0;
}

Mac mac_of(NetDevice const& dev) {
  Mac m{};
  dev.mac(m.bytes.data());
  return m;
}

struct Iface {
  NetDevice* dev = nullptr;
  Ipv4::IfConfig cfg{};

  bool lo() const { return named(dev, "lo"); }
};

#if DAVEOS_CONFIG_SVC_TCP
bool owns(const Iface* iface, Addr4 addr) {
  return iface && iface->dev && iface->cfg.configured &&
         (addr.host == iface->cfg.addr ||
          (iface->lo() && addr.loopback() &&
           addr.same_net(Addr4{iface->cfg.addr}, iface->cfg.netmask)));
}

bool unicast(Addr4 addr, const Iface& iface) {
  /* Exclude 0/8, multicast, reserved, limited and directed broadcasts.
   * Both addresses on a point-to-point /31 are usable. */
  const uint32_t mask = iface.cfg.netmask;
  return addr.host >= 0x01000000u && addr.host < 0xe0000000u &&
         (mask >= 0xfffffffeu || addr.host != (iface.cfg.addr | ~mask));
}
#endif

struct ArpEntry {
  Addr4 ip;
  Mac mac;
  bool valid = false;
};

/* Constant-initialized. A constructor would not run. */
uint16_t g_ping_id = 1;
uint16_t g_ping_seq = 0;
uint16_t g_ip_id = 1;

/* Buffers live in BSS; clear with memset, not value-init (DaveCC chokes
 * on zeroing 64 KiB aggregates in generated code). */
struct Reasm {
  bool used;
  uint32_t src;
  uint32_t dst;
  uint16_t id;
  uint8_t proto;
  uint32_t total;
  bool saw_last;
  uint8_t data[kReasmMax];
  uint8_t have[kReasmMax];
};

Reasm g_reasm[kReasmSlots];

void reasm_clear(Reasm* slot) {
  if (slot != nullptr) {
    std::memset(slot, 0, sizeof(*slot));
  }
}

class Stack {
 public:
  void input(NetDevice* dev, std::span<const uint8_t> frame);
  [[nodiscard]] KStatus send(uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
                             std::span<const uint8_t> payload,
                             uint32_t timeout_ms, char const* oif);
  [[nodiscard]] KStatus set_ifconfig(char const* ifname, Ipv4::IfConfig const& cfg);
  [[nodiscard]] KStatus get_ifconfig(char const* ifname, Ipv4::IfConfig* out);
  [[nodiscard]] KStatus ping(uint32_t dst, uint32_t timeout_ms);
  [[nodiscard]] bool choose_source(Addr4 dst, Addr4& src_out);
#if DAVEOS_CONFIG_SVC_TCP
  bool tcp_route(Addr4 dst, uint32_t& src, bool& local);
#endif
  void device_removed(NetDevice* dev);

 private:
  Iface* find(NetDevice* dev);
  Iface* find(char const* name);
  Iface* ensure(NetDevice* dev);
  void learn(Addr4 ip, Mac const& mac);
  bool lookup(Addr4 ip, Mac& out);
  [[nodiscard]] KStatus transmit(NetDevice* dev, std::span<const uint8_t> frame);
  [[nodiscard]] KStatus send_frame(Iface* iface, Addr4 dst,
                                   std::span<const uint8_t> frame);
  [[nodiscard]] KStatus send_arp_request(Iface* iface, Addr4 tip);
  [[nodiscard]] KStatus send_arp_reply(Iface* iface, std::span<const uint8_t> req);
  void handle_arp(Iface* iface, std::span<const uint8_t> payload);
  [[nodiscard]] KStatus build(Iface* iface, Mac const& dst_mac, Addr4 src, Addr4 dst,
                              uint8_t proto, std::span<const uint8_t> payload,
                              std::array<uint8_t, kMaxFrame>& out, size_t& out_len,
                              uint16_t frag_off = 0, bool more_frag = false,
                              uint16_t ident = 0);
  [[nodiscard]] KStatus send_fragments(Iface* iface, Mac const& dst_mac, Addr4 src,
                                       Addr4 dst, uint8_t proto,
                                       std::span<const uint8_t> payload);
  void deliver_upper(Iface* iface, Mac const& src_mac, Addr4 src, Addr4 dst,
                     uint8_t proto, std::span<const uint8_t> payload);
  void reassemble(Iface* iface, Mac const& src_mac, Addr4 src, Addr4 dst,
                  uint8_t proto, uint16_t id, uint16_t frag_off, bool more,
                  std::span<const uint8_t> piece);
  void handle_icmp(Iface* iface, Mac const& src_mac, Addr4 src,
                   std::span<const uint8_t> ip_packet);
  void handle_ipv4(Iface* iface, Mac const& src_mac, std::span<const uint8_t> payload);
  Iface* pick(Addr4 src, Addr4 dst);
  bool resolve(Iface* iface, Addr4 next_hop, Mac& mac, uint32_t timeout_ms);

  std::array<Iface, kMaxIfaces> ifaces_{};
  std::array<ArpEntry, kArpEntries> arp_{};
  uint32_t ping_dst_ = 0;
  bool ping_waiting_ = false;
  bool ping_got_reply_ = false;
};

Stack g_v4;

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

Iface* Stack::ensure(NetDevice* dev) {
  if (dev == nullptr) {
    return nullptr;
  }
  if (Iface* existing = find(dev); existing != nullptr) {
    return existing;
  }
  for (Iface& i : ifaces_) {
    if (i.dev == nullptr) {
      i.dev = dev;
      i.cfg = {};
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
      i.cfg = {};
    }
  }
}

void Stack::learn(Addr4 ip, Mac const& mac) {
  if (ip.unspecified()) {
    return;
  }
  for (ArpEntry& e : arp_) {
    if (e.valid && e.ip == ip) {
      e.mac = mac;
      return;
    }
  }
  for (ArpEntry& e : arp_) {
    if (!e.valid) {
      e.ip = ip;
      e.mac = mac;
      e.valid = true;
      return;
    }
  }
  /* Evict slot 0. */
  arp_[0].ip = ip;
  arp_[0].mac = mac;
  arp_[0].valid = true;
}

bool Stack::lookup(Addr4 ip, Mac& out) {
  for (ArpEntry const& e : arp_) {
    if (e.valid && e.ip == ip) {
      out = e.mac;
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

KStatus Stack::send_frame(Iface* iface, Addr4 dst, std::span<const uint8_t> frame) {
  if (iface == nullptr || iface->dev == nullptr) {
    return kerr(KError::Inval);
  }
  bool const to_self = iface->cfg.configured &&
                       (dst.host == iface->cfg.addr || dst.loopback());
  if (to_self || iface->lo()) {
    Ns::RxNetGuard rx(Ns::loopback_net());
    Packet::note(iface->dev, frame, true);
    if (frame.size() > kEthHdr) {
      handle_ipv4(iface, mac_of(*iface->dev), frame.subspan(kEthHdr));
    }
    Packet::note(iface->dev, frame, false);
    return kok();
  }
  return transmit(iface->dev, frame);
}

KStatus Stack::send_arp_request(Iface* iface, Addr4 tip) {
  if (iface == nullptr || !iface->cfg.configured || iface->dev == nullptr) {
    return kerr(KError::Inval);
  }
  std::array<uint8_t, kEthHdr + kArpSize> frame{};
  FrameBuf b{frame};
  b.mac(0, Mac::broadcast());
  b.mac(6, mac_of(*iface->dev));
  b.be16(12, Ipv4::kEthArp);
  b.be16(kEthHdr + 0, 1);       /* htype ethernet */
  b.be16(kEthHdr + 2, 0x0800);  /* ptype ipv4 */
  b.u8(kEthHdr + 4, 6);
  b.u8(kEthHdr + 5, 4);
  b.be16(kEthHdr + 6, kArpRequest);
  b.mac(kEthHdr + 8, mac_of(*iface->dev));
  b.be32(kEthHdr + 14, iface->cfg.addr);
  b.fill(kEthHdr + 18, 6, 0);
  b.be32(kEthHdr + 24, tip.host);
  if (!b.ok()) {
    return kerr(KError::Inval);
  }
  return transmit(iface->dev, frame);
}

KStatus Stack::send_arp_reply(Iface* iface, std::span<const uint8_t> req) {
  if (iface == nullptr || iface->dev == nullptr || req.size() < kArpSize) {
    return kerr(KError::Inval);
  }
  FrameView in{req};
  Mac const sha = in.mac(8);
  Addr4 const spa{in.be32(14)};
  if (!in.ok()) {
    return kerr(KError::Inval);
  }
  std::array<uint8_t, kEthHdr + kArpSize> frame{};
  FrameBuf b{frame};
  b.mac(0, sha);
  b.mac(6, mac_of(*iface->dev));
  b.be16(12, Ipv4::kEthArp);
  b.be16(kEthHdr + 0, 1);
  b.be16(kEthHdr + 2, 0x0800);
  b.u8(kEthHdr + 4, 6);
  b.u8(kEthHdr + 5, 4);
  b.be16(kEthHdr + 6, kArpReply);
  b.mac(kEthHdr + 8, mac_of(*iface->dev));
  b.be32(kEthHdr + 14, iface->cfg.addr);
  b.mac(kEthHdr + 18, sha);
  b.be32(kEthHdr + 24, spa.host);
  if (!b.ok()) {
    return kerr(KError::Inval);
  }
  return transmit(iface->dev, frame);
}

void Stack::handle_arp(Iface* iface, std::span<const uint8_t> payload) {
  if (iface == nullptr || !iface->cfg.configured || payload.size() < kArpSize) {
    return;
  }
  FrameView v{payload};
  if (v.be16(0) != 1 || v.be16(2) != 0x0800 || v.u8(4) != 6 || v.u8(5) != 4) {
    return;
  }
  uint16_t const op = v.be16(6);
  Addr4 const spa{v.be32(14)};
  Addr4 const tpa{v.be32(24)};
  Mac const sha = v.mac(8);
  if (!v.ok()) {
    return;
  }
  learn(spa, sha);
  if (op == kArpRequest && tpa.host == iface->cfg.addr) {
    (void)send_arp_reply(iface, payload);
  }
}

KStatus Stack::build(Iface* iface, Mac const& dst_mac, Addr4 src, Addr4 dst,
                     uint8_t proto, std::span<const uint8_t> payload,
                     std::array<uint8_t, kMaxFrame>& out, size_t& out_len,
                     uint16_t frag_off, bool more_frag, uint16_t ident) {
  size_t const total = kEthHdr + kIpHdrMin + payload.size();
  if (total > kMaxFrame || iface == nullptr || iface->dev == nullptr) {
    return kerr(KError::Inval);
  }
  Addr4 const sip = src.unspecified() ? Addr4{iface->cfg.addr} : src;
  uint16_t const id = ident != 0 ? ident : g_ping_id;
  uint16_t frag_word = static_cast<uint16_t>((frag_off / 8) & 0x1fffu);
  if (more_frag) {
    frag_word = static_cast<uint16_t>(frag_word | 0x2000u);
  }
  FrameBuf b{std::span<uint8_t>{out.data(), total}};
  b.fill(0, total, 0);
  b.mac(0, dst_mac);
  b.mac(6, mac_of(*iface->dev));
  b.be16(12, Ipv4::kEthIpv4);
  b.u8(kEthHdr + 0, 0x45); /* v4, ihl=5 */
  b.be16(kEthHdr + 2, static_cast<uint16_t>(kIpHdrMin + payload.size()));
  b.be16(kEthHdr + 4, id);
  b.be16(kEthHdr + 6, frag_word);
  b.u8(kEthHdr + 8, 64); /* TTL */
  b.u8(kEthHdr + 9, proto);
  b.be32(kEthHdr + 12, sip.host);
  b.be32(kEthHdr + 16, dst.host);
  b.be16(kEthHdr + 10, 0);
  b.be16(kEthHdr + 10,
         Checksum::of(std::span<const uint8_t>{out.data() + kEthHdr, kIpHdrMin}));
  b.copy(kEthHdr + kIpHdrMin, payload);
  if (!b.ok()) {
    return kerr(KError::Inval);
  }
  out_len = total;
  return kok();
}

KStatus Stack::send_fragments(Iface* iface, Mac const& dst_mac, Addr4 src,
                              Addr4 dst, uint8_t proto,
                              std::span<const uint8_t> payload) {
  uint16_t id = g_ip_id++;
  if (g_ip_id == 0) {
    g_ip_id = 1;
  }
  size_t off = 0;
  while (off < payload.size()) {
    size_t chunk = payload.size() - off;
    bool more = false;
    if (chunk > kFragChunk) {
      chunk = kFragChunk;
      more = true;
    }
    std::array<uint8_t, kMaxFrame> frame{};
    size_t frame_len = 0;
    if (auto st = build(iface, dst_mac, src, dst, proto,
                        payload.subspan(off, chunk), frame, frame_len,
                        static_cast<uint16_t>(off), more, id);
        !st) {
      return st;
    }
    if (auto st = send_frame(iface, dst, {frame.data(), frame_len}); !st) {
      return st;
    }
    off += chunk;
  }
  return kok();
}

void Stack::deliver_upper(Iface* iface, Mac const& src_mac, Addr4 src, Addr4 dst,
                          uint8_t proto, std::span<const uint8_t> payload) {
  (void)dst;
  if (proto == kIpProtoIcmp) {
    size_t const ip_len = kIpHdrMin + payload.size();
    std::unique_ptr<uint8_t[]> heap;
    uint8_t stack_ip[kIpHdrMin + 576];
    uint8_t* ip = stack_ip;
    if (ip_len > sizeof(stack_ip)) {
      heap.reset(new (std::nothrow) uint8_t[ip_len]());
      if (!heap) {
        return;
      }
      ip = heap.get();
    } else {
      std::memset(ip, 0, ip_len);
    }
    ip[0] = 0x45;
    ip[2] = static_cast<uint8_t>(ip_len >> 8);
    ip[3] = static_cast<uint8_t>(ip_len);
    ip[8] = 64;
    ip[9] = kIpProtoIcmp;
    ip[12] = static_cast<uint8_t>(src.host >> 24);
    ip[13] = static_cast<uint8_t>(src.host >> 16);
    ip[14] = static_cast<uint8_t>(src.host >> 8);
    ip[15] = static_cast<uint8_t>(src.host);
    ip[16] = static_cast<uint8_t>(dst.host >> 24);
    ip[17] = static_cast<uint8_t>(dst.host >> 16);
    ip[18] = static_cast<uint8_t>(dst.host >> 8);
    ip[19] = static_cast<uint8_t>(dst.host);
    if (payload.size() > 0) {
      std::memcpy(ip + kIpHdrMin, payload.data(), payload.size());
    }
    handle_icmp(iface, src_mac, src, {ip, ip_len});
  } else if (proto == kIpProtoUdp) {
    if (payload.size() >= 8) {
      Udp::input(src.host, dst.host, payload, iface->dev);
    }
  } else if (proto == kIpProtoTcp) {
#if DAVEOS_CONFIG_SVC_TCP
    if (owns(iface, dst) && unicast(dst, *iface) && unicast(src, *iface) &&
        (iface->lo() || (!src.loopback() && !dst.loopback()))) {
      DaveosTcpPacket packet{};
      packet.family = DAVEOS_AF_INET;
      packet.src = src.host;
      packet.dst = dst.host;
      service_tcp_input(packet, payload);
    }
#else
    if (payload.size() >= 20) {
      Tcp::input(src.host, dst.host, payload);
    }
#endif
  }
}

void Stack::reassemble(Iface* iface, Mac const& src_mac, Addr4 src, Addr4 dst,
                       uint8_t proto, uint16_t id, uint16_t frag_off, bool more,
                       std::span<const uint8_t> piece) {
  if (frag_off + piece.size() > kReasmMax) {
    return;
  }
  Reasm* slot = nullptr;
  for (Reasm& r : g_reasm) {
    if (r.used && r.src == src.host && r.dst == dst.host && r.id == id &&
        r.proto == proto) {
      slot = &r;
      break;
    }
  }
  if (slot == nullptr) {
    for (Reasm& r : g_reasm) {
      if (!r.used) {
        slot = &r;
        break;
      }
    }
  }
  if (slot == nullptr) {
    slot = &g_reasm[0];
    reasm_clear(slot);
  }
  if (!slot->used) {
    slot->used = true;
    slot->src = src.host;
    slot->dst = dst.host;
    slot->id = id;
    slot->proto = proto;
  }
  if (piece.size() > 0) {
    std::memcpy(slot->data + frag_off, piece.data(), piece.size());
    for (size_t i = 0; i < piece.size(); i++) {
      slot->have[frag_off + i] = 1;
    }
  }
  if (!more) {
    if (slot->saw_last && slot->total != frag_off + piece.size()) {
      reasm_clear(slot);
      return;
    }
    slot->saw_last = true;
    slot->total = static_cast<uint32_t>(frag_off + piece.size());
  }
  if (!slot->saw_last) {
    return;
  }
  for (uint32_t i = 0; i < slot->total; i++) {
    if (slot->have[i] == 0) {
      return;
    }
  }
  uint8_t proto_copy = slot->proto;
  uint32_t total = slot->total;
  Addr4 src_copy{slot->src};
  Addr4 dst_copy{slot->dst};
#if DAVEOS_CONFIG_SVC_TCP
  if (proto_copy == kIpProtoTcp) {
    /* The handoff copies the bytes without reentering IP. */
    deliver_upper(iface, src_mac, src_copy, dst_copy, proto_copy,
                  {slot->data, total});
    reasm_clear(slot);
    return;
  }
#endif
  auto data = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[total]);
  if (!data) {
    reasm_clear(slot);
    return;
  }
  std::memcpy(data.get(), slot->data, total);
  reasm_clear(slot);
  deliver_upper(iface, src_mac, src_copy, dst_copy, proto_copy,
                {data.get(), total});
}

void Stack::handle_icmp(Iface* iface, Mac const& src_mac, Addr4 src,
                        std::span<const uint8_t> ip_packet) {
  if (ip_packet.size() < kIpHdrMin + kIcmpHdr) {
    return;
  }
  size_t const ihl = (ip_packet[0] & 0x0fu) * 4u;
  if (ihl < kIpHdrMin || ip_packet.size() < ihl + kIcmpHdr) {
    return;
  }
  std::span<const uint8_t> const icmp = ip_packet.subspan(ihl);
  if (Checksum::of(icmp) != 0) {
    return;
  }
  FrameView v{icmp};
  uint8_t const type = v.u8(0);
  if (type == kIcmpEchoReply) {
    uint16_t const id = v.be16(4);
    uint16_t const seq = v.be16(6);
    if (v.ok() && ping_waiting_ && src.host == ping_dst_ && id == g_ping_id &&
        seq == g_ping_seq) {
      ping_got_reply_ = true;
      ping_waiting_ = false;
    }
    return;
  }
  if (type != kIcmpEcho || !iface->cfg.configured) {
    return;
  }
  size_t const icmp_len = icmp.size();
  if (kEthHdr + kIpHdrMin + icmp_len > kMaxFrame) {
    return;
  }
  std::array<uint8_t, kMaxFrame> icmp_buf{};
  FrameBuf reply{std::span<uint8_t>{icmp_buf.data(), icmp_len}};
  reply.copy(0, icmp.first(icmp_len));
  reply.u8(0, kIcmpEchoReply);
  reply.be16(2, 0);
  reply.be16(2, Checksum::of(std::span<const uint8_t>{icmp_buf.data(), icmp_len}));
  if (!reply.ok()) {
    return;
  }

  std::array<uint8_t, kMaxFrame> frame{};
  size_t frame_len = 0;
  if (!build(iface, src_mac, Addr4{}, src, kIpProtoIcmp,
             {icmp_buf.data(), icmp_len}, frame, frame_len)) {
    return;
  }
  (void)send_frame(iface, src, {frame.data(), frame_len});
}

void Stack::handle_ipv4(Iface* iface, Mac const& src_mac,
                        std::span<const uint8_t> payload) {
  if (payload.size() < kIpHdrMin) {
    return;
  }
  FrameView v{payload};
  if ((v.u8(0) >> 4) != 4) {
    return;
  }
  size_t const ihl = (v.u8(0) & 0x0fu) * 4u;
  if (ihl < kIpHdrMin || payload.size() < ihl) {
    return;
  }
  uint16_t const total = v.be16(2);
  if (!v.ok() || total < ihl || total > payload.size()) {
    return;
  }
  if (Checksum::of(payload.first(ihl)) != 0) {
    return;
  }
  Addr4 const dst{v.be32(16)};
  Addr4 const src{v.be32(12)};
  learn(src, src_mac);
  if (iface->cfg.configured) {
    bool for_us = dst.host == iface->cfg.addr || dst.limited_broadcast();
    if (!for_us && iface->lo() &&
        dst.same_net(Addr4{iface->cfg.addr}, iface->cfg.netmask)) {
      for_us = true; /* any address in the configured net on lo, including 127/8 */
    }
    if (!for_us) {
      return;
    }
  }
  uint8_t const proto = v.u8(9);
#if DAVEOS_CONFIG_SVC_TCP
  /* Reject foreign fragments before they can enter the shared reassembler. */
  if (proto == kIpProtoTcp && Ns::rx_net() != Ns::init_net()) {
    return;
  }
#endif
  uint16_t const frag_word = v.be16(6);
  uint16_t const frag_off = static_cast<uint16_t>((frag_word & 0x1fffu) * 8u);
  bool const more = (frag_word & 0x2000u) != 0;
  uint16_t const id = v.be16(4);
  auto piece = payload.subspan(ihl, total - ihl);
  if (more || frag_off != 0) {
    reassemble(iface, src_mac, src, dst, proto, id, frag_off, more, piece);
    return;
  }
  deliver_upper(iface, src_mac, src, dst, proto, piece);
}

Iface* Stack::pick(Addr4 src, Addr4 dst) {
  if (!src.unspecified()) {
    for (Iface& i : ifaces_) {
      if (i.dev != nullptr && i.cfg.configured && i.cfg.addr == src.host) {
        return &i;
      }
    }
    return nullptr;
  }
  /* DHCP / directed broadcast: prefer a non-lo NIC even if unconfigured. */
  if (dst.limited_broadcast()) {
    for (Iface& i : ifaces_) {
      if (i.dev != nullptr && !i.lo()) {
        return &i;
      }
    }
    /* Device may be registered but never seen by IPv4 yet (pre-DHCP). */
    for (size_t i = 0; i < NetRegistry::count(); i++) {
      NetDevice* dev = NetRegistry::at(i);
      if (dev == nullptr || named(dev, "lo")) {
        continue;
      }
      if (Iface* iface = ensure(dev); iface != nullptr) {
        return iface;
      }
    }
  }
  if (dst.loopback()) {
    for (Iface& i : ifaces_) {
      if (i.dev != nullptr && i.cfg.configured &&
          Addr4{i.cfg.addr}.loopback()) {
        return &i;
      }
    }
  }
  for (Iface& i : ifaces_) {
    if (i.dev != nullptr && i.cfg.configured && i.cfg.addr == dst.host) {
      return &i;
    }
  }
  for (Iface& i : ifaces_) {
    if (i.dev != nullptr && i.cfg.configured &&
        dst.same_net(Addr4{i.cfg.addr}, i.cfg.netmask)) {
      return &i;
    }
  }
  for (Iface& i : ifaces_) {
    if (i.dev != nullptr && i.cfg.configured && !i.lo()) {
      return &i;
    }
  }
  for (Iface& i : ifaces_) {
    if (i.dev != nullptr && i.cfg.configured) {
      return &i;
    }
  }
  return nullptr;
}

bool Stack::choose_source(Addr4 dst, Addr4& src_out) {
  Iface* iface = pick(Addr4{}, dst);
  if (iface == nullptr || !iface->cfg.configured || iface->cfg.addr == 0) {
    return false;
  }
  src_out = Addr4{iface->cfg.addr};
  return true;
}

#if DAVEOS_CONFIG_SVC_TCP
bool Stack::tcp_route(Addr4 dst, uint32_t& src, bool& local) {
  if (dst.limited_broadcast()) return false;
  Iface* target = pick(Addr4{}, dst);
  if (!target || !target->cfg.configured || !unicast(dst, *target)) return false;
  local = owns(target, dst);
  if (dst.loopback() && (!local || !target->lo())) return false;
  if (src == 0) src = target->cfg.addr;
  const Addr4 from{src};
  Iface* out = from.loopback() ? pick(Addr4{}, from) : pick(from, dst);
  if (!owns(out, from) || !unicast(from, *out)) return false;
  if (local) return true;
  /* pick() can fall back to lo even for a remote destination. Also check
   * the route on the actual egress interface for a bound source. */
  return !out->lo() && !from.loopback() && unicast(dst, *out) &&
         (dst.same_net(from, out->cfg.netmask) || out->cfg.gateway != 0);
}
#endif

bool Stack::resolve(Iface* iface, Addr4 next_hop, Mac& mac, uint32_t timeout_ms) {
  if (lookup(next_hop, mac)) {
    return true;
  }
  (void)send_arp_request(iface, next_hop);
  uint64_t const deadline =
      timer.monotonic_ns() + static_cast<uint64_t>(timeout_ms) * 1000000ull;
  while (timer.monotonic_ns() < deadline) {
    if (lookup(next_hop, mac)) {
      return true;
    }
    /* IRQ path fills ARP; yield a tick. */
    scheduler.delay(1);
    (void)send_arp_request(iface, next_hop);
  }
  return lookup(next_hop, mac);
}

void Stack::input(NetDevice* dev, std::span<const uint8_t> frame) {
  if (dev == nullptr || frame.size() < kEthHdr) {
    return;
  }
  Packet::note(dev, frame, false);
  Iface* iface = ensure(dev);
  if (iface == nullptr) {
    return;
  }
  FrameView v{frame};
  uint16_t const type = v.be16(12);
  Mac const src_mac = v.mac(6);
  if (!v.ok()) {
    return;
  }
  auto payload = frame.subspan(kEthHdr);
  if (type == Ipv4::kEthArp) {
    handle_arp(iface, payload);
  } else if (type == Ipv4::kEthIpv4) {
    handle_ipv4(iface, src_mac, payload);
  } else if (type == Ipv6::kEthIpv6) {
    uint8_t mac[6]{};
    src_mac.store(mac);
    Ipv6::input(dev, mac, payload);
  }
}

KStatus Stack::send(uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
                    std::span<const uint8_t> payload, uint32_t timeout_ms,
                    char const* oif) {
  Addr4 const src{src_ip};
  Addr4 const dst{dst_ip};
  Iface* iface = nullptr;
  if (oif != nullptr && oif[0] != '\0') {
    iface = find(oif);
    if (iface == nullptr) {
      NetDevice* dev = NetRegistry::find(oif);
      if (dev == nullptr) {
        return kerr(KError::NotFound);
      }
      iface = ensure(dev);
    }
  } else {
    iface = pick(src, dst);
  }
  if (iface == nullptr || iface->dev == nullptr) {
    return kerr(KError::Inval);
  }
  if (!dst.limited_broadcast() && !iface->cfg.configured) {
    return kerr(KError::Inval);
  }

  Mac dst_mac{};
  if (dst.limited_broadcast()) {
    dst_mac = Mac::broadcast();
  } else {
    Addr4 next_hop = dst;
    bool const local =
        dst.host == iface->cfg.addr || dst.loopback() || iface->lo();
    if (!local && !dst.same_net(Addr4{iface->cfg.addr}, iface->cfg.netmask)) {
      if (iface->cfg.gateway == 0) {
        return kerr(KError::Inval);
      }
      next_hop = Addr4{iface->cfg.gateway};
    }
    if (local) {
      dst_mac = mac_of(*iface->dev);
    } else if (!lookup(next_hop, dst_mac)) {
      /* timeout_ms == 0 stays non-blocking for callers on the RX path
       * (TCP retransmit). A syscall such as UDP waits out the ARP reply. */
      if (timeout_ms == 0 || !resolve(iface, next_hop, dst_mac, timeout_ms)) {
        if (timeout_ms == 0) {
          (void)send_arp_request(iface, next_hop);
        }
        return kerr(KError::Again);
      }
    }
  }

  if (kIpHdrMin + payload.size() > kIpMtu) {
    return send_fragments(iface, dst_mac, src, dst, proto, payload);
  }
  std::array<uint8_t, kMaxFrame> frame{};
  size_t frame_len = 0;
  if (auto st = build(iface, dst_mac, src, dst, proto, payload, frame, frame_len);
      !st) {
    return st;
  }
  return send_frame(iface, dst, {frame.data(), frame_len});
}

KStatus Stack::set_ifconfig(char const* ifname, Ipv4::IfConfig const& cfg) {
  NetDevice* dev = NetRegistry::find(ifname);
  if (dev == nullptr) {
    return kerr(KError::NotFound);
  }
  Iface* iface = ensure(dev);
  if (iface == nullptr) {
    return kerr(KError::Nomem);
  }
  IrqSave lock;
  iface->cfg = cfg;
  iface->cfg.configured = (cfg.addr != 0);
  if (iface->cfg.configured) {
    learn(Addr4{cfg.addr}, mac_of(*dev));
  }
  return kok();
}

KStatus Stack::get_ifconfig(char const* ifname, Ipv4::IfConfig* out) {
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  Iface* iface = find(ifname);
  if (iface == nullptr) {
    /* Device may exist but never seen by IPv4 yet. */
    NetDevice* dev = NetRegistry::find(ifname);
    if (dev == nullptr) {
      return kerr(KError::NotFound);
    }
    iface = ensure(dev);
    if (iface == nullptr) {
      return kerr(KError::Nomem);
    }
  }
  IrqSave lock;
  *out = iface->cfg;
  return kok();
}

KStatus Stack::ping(uint32_t dst_ip, uint32_t timeout_ms) {
  /* Same routing as send — the first configured iface is loopback. */
  Addr4 const dst{dst_ip};
  Iface* iface = pick(Addr4{}, dst);
  if (iface == nullptr) {
    return kerr(KError::Inval);
  }

  Addr4 next_hop = dst;
  /* Local only for our own address or 127/8 via lo — not every dst on lo. */
  bool const local = dst.host == iface->cfg.addr ||
                     (iface->lo() && dst.loopback());
  if (!local && !dst.same_net(Addr4{iface->cfg.addr}, iface->cfg.netmask)) {
    if (iface->cfg.gateway == 0) {
      return kerr(KError::Inval);
    }
    next_hop = Addr4{iface->cfg.gateway};
  }

  Mac dst_mac{};
  if (local) {
    dst_mac = mac_of(*iface->dev);
  } else if (!resolve(iface, next_hop, dst_mac,
                      timeout_ms > 0 ? timeout_ms : 1000u)) {
    return kerr(KError::Again);
  }

  std::array<uint8_t, 16> icmp{};
  FrameBuf b{icmp};
  b.u8(0, kIcmpEcho);
  b.be16(4, g_ping_id);
  g_ping_seq = static_cast<uint16_t>(g_ping_seq + 1);
  b.be16(6, g_ping_seq);
  for (size_t i = 8; i < icmp.size(); i++) {
    b.u8(i, static_cast<uint8_t>('a' + (i - 8)));
  }
  b.be16(2, 0);
  b.be16(2, Checksum::of(icmp));
  if (!b.ok()) {
    return kerr(KError::Inval);
  }

  {
    IrqSave lock;
    ping_dst_ = dst.host;
    ping_waiting_ = true;
    ping_got_reply_ = false;
  }

  std::array<uint8_t, kMaxFrame> frame{};
  size_t frame_len = 0;
  if (auto st = build(iface, dst_mac, Addr4{}, dst, kIpProtoIcmp, icmp, frame,
                      frame_len);
      !st) {
    ping_waiting_ = false;
    return st;
  }
  if (auto st = send_frame(iface, dst, {frame.data(), frame_len}); !st) {
    ping_waiting_ = false;
    return st;
  }

  /* Local ping completes inside send_frame via the ICMP reply loopback. */
  if (ping_got_reply_) {
    return kok();
  }

  uint64_t const deadline =
      timer.monotonic_ns() + static_cast<uint64_t>(timeout_ms) * 1000000ull;
  while (timer.monotonic_ns() < deadline) {
    if (ping_got_reply_) {
      return kok();
    }
    scheduler.delay(1);
  }
  ping_waiting_ = false;
  return kerr(KError::Again);
}

}  // namespace

namespace Ipv4 {

#if DAVEOS_CONFIG_SVC_TCP
bool tcp_route(uint32_t dst, uint32_t& src, bool& local) {
  return g_v4.tcp_route(Addr4{dst}, src, local);
}
#endif

KStatus send(uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
             std::span<const uint8_t> payload, uint32_t timeout_ms,
             char const* oif) {
  return g_v4.send(src_ip, dst_ip, proto, payload, timeout_ms, oif);
}

void input(NetDevice* dev, std::span<const uint8_t> frame) {
  g_v4.input(dev, frame);
}

KStatus set_ifconfig(char const* ifname, IfConfig const& cfg) {
  return g_v4.set_ifconfig(ifname, cfg);
}

KStatus get_ifconfig(char const* ifname, IfConfig* out) {
  return g_v4.get_ifconfig(ifname, out);
}

void device_removed(NetDevice* dev) { g_v4.device_removed(dev); }

KStatus ping(uint32_t dst, uint32_t timeout_ms) { return g_v4.ping(dst, timeout_ms); }

bool choose_source(uint32_t dst, uint32_t* src_out) {
  if (src_out == nullptr) {
    return false;
  }
  Addr4 src{};
  if (!g_v4.choose_source(Addr4{dst}, src)) {
    return false;
  }
  *src_out = src.host;
  return true;
}

}  // namespace Ipv4
