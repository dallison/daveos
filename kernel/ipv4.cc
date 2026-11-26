#include "ipv4.h"

#include "irqsave.h"
#include "thread.h"
#include "timer.h"
#include "tcp.h"
#include "udp.h"

#include <array>
#include <cstring>
#include <span>

namespace {

constexpr size_t kEthHdr = 14;
constexpr size_t kArpSize = 28;
constexpr size_t kIpHdrMin = 20;
constexpr size_t kIcmpHdr = 8;
constexpr size_t kMaxFrame = 1514;
constexpr size_t kArpEntries = 16;
constexpr size_t kMaxIfaces = 8;

constexpr uint16_t kArpRequest = 1;
constexpr uint16_t kArpReply = 2;
constexpr uint8_t kIpProtoIcmp = 1;
constexpr uint8_t kIpProtoTcp = 6;
constexpr uint8_t kIpProtoUdp = 17;
constexpr uint8_t kIcmpEcho = 8;
constexpr uint8_t kIcmpEchoReply = 0;

struct IfaceState {
  NetDevice* dev = nullptr;
  Ipv4::IfConfig cfg{};
};

struct ArpEntry {
  uint32_t ip = 0;
  uint8_t mac[6]{};
  bool valid = false;
};

IfaceState g_ifaces[kMaxIfaces]{};
ArpEntry g_arp[kArpEntries]{};

uint16_t g_ping_id = 1;
uint16_t g_ping_seq = 0;
uint32_t g_ping_dst = 0;
bool g_ping_waiting = false;
bool g_ping_got_reply = false;

uint16_t be16(uint8_t const* p) {
  return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

uint32_t be32(uint8_t const* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

void put_be16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v >> 8);
  p[1] = static_cast<uint8_t>(v);
}

void put_be32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

uint16_t ip_checksum(std::span<uint8_t const> data) {
  uint32_t sum = 0;
  for (size_t i = 0; i + 1 < data.size(); i += 2) {
    sum += (static_cast<uint16_t>(data[i]) << 8) | data[i + 1];
  }
  if ((data.size() & 1u) != 0) {
    sum += static_cast<uint16_t>(data.back()) << 8;
  }
  while ((sum >> 16) != 0) {
    sum = (sum & 0xffffu) + (sum >> 16);
  }
  return static_cast<uint16_t>(~sum);
}

IfaceState* find_iface(NetDevice* dev) {
  for (IfaceState& i : g_ifaces) {
    if (i.dev == dev) {
      return &i;
    }
  }
  return nullptr;
}

IfaceState* find_iface(char const* name) {
  if (name == nullptr) {
    return nullptr;
  }
  for (IfaceState& i : g_ifaces) {
    if (i.dev != nullptr && i.dev->name() != nullptr &&
        std::strcmp(i.dev->name(), name) == 0) {
      return &i;
    }
  }
  return nullptr;
}

IfaceState* ensure_iface(NetDevice* dev) {
  if (dev == nullptr) {
    return nullptr;
  }
  if (IfaceState* existing = find_iface(dev); existing != nullptr) {
    return existing;
  }
  for (IfaceState& i : g_ifaces) {
    if (i.dev == nullptr) {
      i.dev = dev;
      i.cfg = {};
      return &i;
    }
  }
  return nullptr;
}

void arp_learn(uint32_t ip, uint8_t const mac[6]) {
  if (ip == 0) {
    return;
  }
  for (ArpEntry& e : g_arp) {
    if (e.valid && e.ip == ip) {
      std::memcpy(e.mac, mac, 6);
      return;
    }
  }
  for (ArpEntry& e : g_arp) {
    if (!e.valid) {
      e.ip = ip;
      std::memcpy(e.mac, mac, 6);
      e.valid = true;
      return;
    }
  }
  /* Evict slot 0. */
  g_arp[0].ip = ip;
  std::memcpy(g_arp[0].mac, mac, 6);
  g_arp[0].valid = true;
}

bool arp_lookup(uint32_t ip, uint8_t out[6]) {
  for (ArpEntry const& e : g_arp) {
    if (e.valid && e.ip == ip) {
      std::memcpy(out, e.mac, 6);
      return true;
    }
  }
  return false;
}

KStatus transmit_raw(NetDevice* dev, std::span<uint8_t const> frame) {
  if (dev == nullptr) {
    return kerr(KError::Inval);
  }
  return dev->transmit(frame);
}

void handle_ipv4(IfaceState* iface, uint8_t const src_mac[6],
                 std::span<uint8_t const> payload);

/* Local delivery when dst is our address (ping self / loopback). */
KStatus send_ipv4_frame(IfaceState* iface, uint32_t dst_ip,
                        std::span<uint8_t const> frame) {
  if (iface == nullptr || iface->dev == nullptr) {
    return kerr(KError::Inval);
  }
  bool const to_self =
      iface->cfg.configured &&
      (dst_ip == iface->cfg.addr || (dst_ip & 0xff000000u) == 0x7f000000u);
  bool const is_lo = iface->dev->name() != nullptr &&
                     std::strcmp(iface->dev->name(), "lo") == 0;
  if (to_self || is_lo) {
    uint8_t mac[6]{};
    iface->dev->mac(mac);
    if (frame.size() > kEthHdr) {
      handle_ipv4(iface, mac, frame.subspan(kEthHdr));
    }
    return kok();
  }
  return transmit_raw(iface->dev, frame);
}

KStatus send_arp_request(IfaceState* iface, uint32_t tip) {
  if (iface == nullptr || !iface->cfg.configured || iface->dev == nullptr) {
    return kerr(KError::Inval);
  }
  std::array<uint8_t, kEthHdr + kArpSize> frame{};
  std::memset(frame.data(), 0xff, 6); /* broadcast */
  iface->dev->mac(frame.data() + 6);
  put_be16(frame.data() + 12, Ipv4::kEthArp);

  uint8_t* a = frame.data() + kEthHdr;
  put_be16(a + 0, 1);          /* htype ethernet */
  put_be16(a + 2, 0x0800);     /* ptype ipv4 */
  a[4] = 6;
  a[5] = 4;
  put_be16(a + 6, kArpRequest);
  iface->dev->mac(a + 8);
  put_be32(a + 14, iface->cfg.addr);
  std::memset(a + 18, 0, 6);
  put_be32(a + 24, tip);
  return transmit_raw(iface->dev, frame);
}

KStatus send_arp_reply(IfaceState* iface, uint8_t const* req) {
  /* req points at ARP payload. */
  std::array<uint8_t, kEthHdr + kArpSize> frame{};
  std::memcpy(frame.data(), req + 8, 6); /* dst = requester SHA */
  iface->dev->mac(frame.data() + 6);
  put_be16(frame.data() + 12, Ipv4::kEthArp);

  uint8_t* a = frame.data() + kEthHdr;
  put_be16(a + 0, 1);
  put_be16(a + 2, 0x0800);
  a[4] = 6;
  a[5] = 4;
  put_be16(a + 6, kArpReply);
  iface->dev->mac(a + 8);
  put_be32(a + 14, iface->cfg.addr);
  std::memcpy(a + 18, req + 8, 6);
  put_be32(a + 24, be32(req + 14));
  return transmit_raw(iface->dev, frame);
}

void handle_arp(IfaceState* iface, std::span<uint8_t const> payload) {
  if (iface == nullptr || !iface->cfg.configured || payload.size() < kArpSize) {
    return;
  }
  if (be16(payload.data()) != 1 || be16(payload.data() + 2) != 0x0800) {
    return;
  }
  if (payload[4] != 6 || payload[5] != 4) {
    return;
  }
  uint16_t op = be16(payload.data() + 6);
  uint32_t spa = be32(payload.data() + 14);
  uint32_t tpa = be32(payload.data() + 24);
  arp_learn(spa, payload.data() + 8);
  if (op == kArpRequest && tpa == iface->cfg.addr) {
    (void)send_arp_reply(iface, payload.data());
  }
}

KStatus build_ipv4(IfaceState* iface, uint8_t const dst_mac[6], uint32_t src_ip,
                   uint32_t dst_ip, uint8_t proto,
                   std::span<uint8_t const> payload,
                   std::array<uint8_t, kMaxFrame>* out, size_t* out_len) {
  size_t total = kEthHdr + kIpHdrMin + payload.size();
  if (total > kMaxFrame || iface == nullptr || iface->dev == nullptr) {
    return kerr(KError::Inval);
  }
  uint32_t sip = src_ip != 0 ? src_ip : iface->cfg.addr;
  std::memset(out->data(), 0, total);
  std::memcpy(out->data(), dst_mac, 6);
  iface->dev->mac(out->data() + 6);
  put_be16(out->data() + 12, Ipv4::kEthIpv4);

  uint8_t* ip = out->data() + kEthHdr;
  ip[0] = 0x45; /* v4, ihl=5 */
  put_be16(ip + 2, static_cast<uint16_t>(kIpHdrMin + payload.size()));
  put_be16(ip + 4, g_ping_id); /* identification */
  ip[8] = 64;                  /* TTL */
  ip[9] = proto;
  put_be32(ip + 12, sip);
  put_be32(ip + 16, dst_ip);
  put_be16(ip + 10, 0);
  put_be16(ip + 10, ip_checksum({ip, kIpHdrMin}));
  std::memcpy(ip + kIpHdrMin, payload.data(), payload.size());
  *out_len = total;
  return kok();
}

void handle_icmp(IfaceState* iface, uint8_t const src_mac[6], uint32_t src_ip,
                 std::span<uint8_t const> ip_packet) {
  if (ip_packet.size() < kIpHdrMin + kIcmpHdr) {
    return;
  }
  size_t ihl = (ip_packet[0] & 0x0fu) * 4u;
  if (ihl < kIpHdrMin || ip_packet.size() < ihl + kIcmpHdr) {
    return;
  }
  std::span<uint8_t const> icmp = ip_packet.subspan(ihl);
  uint8_t type = icmp[0];
  if (type == kIcmpEchoReply) {
    uint16_t id = be16(icmp.data() + 4);
    uint16_t seq = be16(icmp.data() + 6);
    if (g_ping_waiting && src_ip == g_ping_dst && id == g_ping_id &&
        seq == g_ping_seq) {
      g_ping_got_reply = true;
      g_ping_waiting = false;
    }
    return;
  }
  if (type != kIcmpEcho || !iface->cfg.configured) {
    return;
  }
  /* Echo reply: copy payload, flip type, recompute checksum. */
  size_t icmp_len = icmp.size();
  if (kEthHdr + kIpHdrMin + icmp_len > kMaxFrame) {
    return;
  }
  std::array<uint8_t, kMaxFrame> icmp_buf{};
  std::memcpy(icmp_buf.data(), icmp.data(), icmp_len);
  icmp_buf[0] = kIcmpEchoReply;
  put_be16(icmp_buf.data() + 2, 0);
  put_be16(icmp_buf.data() + 2,
           ip_checksum({icmp_buf.data(), icmp_len}));

  std::array<uint8_t, kMaxFrame> frame{};
  size_t frame_len = 0;
  if (!build_ipv4(iface, src_mac, 0, src_ip, kIpProtoIcmp,
                  {icmp_buf.data(), icmp_len}, &frame, &frame_len)) {
    return;
  }
  (void)send_ipv4_frame(iface, src_ip, {frame.data(), frame_len});
}

void handle_ipv4(IfaceState* iface, uint8_t const src_mac[6],
                 std::span<uint8_t const> payload) {
  if (payload.size() < kIpHdrMin) {
    return;
  }
  if ((payload[0] >> 4) != 4) {
    return;
  }
  size_t ihl = (payload[0] & 0x0fu) * 4u;
  if (ihl < kIpHdrMin || payload.size() < ihl) {
    return;
  }
  uint16_t total = be16(payload.data() + 2);
  if (total < ihl || total > payload.size()) {
    return;
  }
  uint32_t dst = be32(payload.data() + 16);
  uint32_t src = be32(payload.data() + 12);
  arp_learn(src, src_mac);
  if (iface->cfg.configured) {
    bool for_us = dst == iface->cfg.addr || dst == 0xffffffffu;
    bool is_lo = iface->dev != nullptr && iface->dev->name() != nullptr &&
                 std::strcmp(iface->dev->name(), "lo") == 0;
    if (!for_us && is_lo &&
        (dst & iface->cfg.netmask) ==
            (iface->cfg.addr & iface->cfg.netmask)) {
      for_us = true; /* any 127/8 on lo */
    }
    if (!for_us) {
      return;
    }
  }
  uint8_t proto = payload[9];
  if (proto == kIpProtoIcmp) {
    handle_icmp(iface, src_mac, src, payload.first(total));
  } else if (proto == kIpProtoUdp) {
    if (total >= ihl + 8) {
      Udp::input(src, dst, payload.subspan(ihl, total - ihl));
    }
  } else if (proto == kIpProtoTcp) {
    if (total >= ihl + 20) {
      Tcp::input(src, dst, payload.subspan(ihl, total - ihl));
    }
  }
}

bool is_lo_iface(IfaceState const& i) {
  return i.dev != nullptr && i.dev->name() != nullptr &&
         std::strcmp(i.dev->name(), "lo") == 0;
}

IfaceState* pick_iface_for(uint32_t src_ip, uint32_t dst_ip) {
  if (src_ip != 0) {
    for (IfaceState& i : g_ifaces) {
      if (i.dev != nullptr && i.cfg.configured && i.cfg.addr == src_ip) {
        return &i;
      }
    }
    return nullptr;
  }
  /* DHCP / directed broadcast: prefer a non-lo NIC even if unconfigured. */
  if (dst_ip == 0xffffffffu) {
    for (IfaceState& i : g_ifaces) {
      if (i.dev != nullptr && !is_lo_iface(i)) {
        return &i;
      }
    }
    /* Device may be registered but never seen by IPv4 yet (pre-DHCP). */
    for (size_t i = 0; i < NetRegistry::count(); i++) {
      NetDevice* dev = NetRegistry::at(i);
      if (dev == nullptr ||
          (dev->name() != nullptr && std::strcmp(dev->name(), "lo") == 0)) {
        continue;
      }
      if (IfaceState* iface = ensure_iface(dev); iface != nullptr) {
        return iface;
      }
    }
  }
  if ((dst_ip & 0xff000000u) == 0x7f000000u) {
    for (IfaceState& i : g_ifaces) {
      if (i.dev != nullptr && i.cfg.configured &&
          (i.cfg.addr & 0xff000000u) == 0x7f000000u) {
        return &i;
      }
    }
  }
  for (IfaceState& i : g_ifaces) {
    if (i.dev != nullptr && i.cfg.configured && i.cfg.addr == dst_ip) {
      return &i;
    }
  }
  for (IfaceState& i : g_ifaces) {
    if (i.dev != nullptr && i.cfg.configured &&
        (dst_ip & i.cfg.netmask) == (i.cfg.addr & i.cfg.netmask)) {
      return &i;
    }
  }
  for (IfaceState& i : g_ifaces) {
    if (i.dev != nullptr && i.cfg.configured && !is_lo_iface(i)) {
      return &i;
    }
  }
  for (IfaceState& i : g_ifaces) {
    if (i.dev != nullptr && i.cfg.configured) {
      return &i;
    }
  }
  return nullptr;
}

bool resolve_mac(IfaceState* iface, uint32_t next_hop, uint8_t mac[6],
                 uint32_t timeout_ms) {
  if (arp_lookup(next_hop, mac)) {
    return true;
  }
  (void)send_arp_request(iface, next_hop);
  uint64_t deadline =
      timer.monotonic_ns() + static_cast<uint64_t>(timeout_ms) * 1000000ull;
  while (timer.monotonic_ns() < deadline) {
    if (arp_lookup(next_hop, mac)) {
      return true;
    }
    /* IRQ path fills ARP; yield a tick. */
    scheduler.delay(1);
    (void)send_arp_request(iface, next_hop);
  }
  return arp_lookup(next_hop, mac);
}

}  // namespace

namespace Ipv4 {

KStatus send(uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
             std::span<const uint8_t> payload, uint32_t timeout_ms) {
  IfaceState* iface = pick_iface_for(src_ip, dst_ip);
  if (iface == nullptr || iface->dev == nullptr) {
    return kerr(KError::Inval);
  }
  bool const bcast = dst_ip == 0xffffffffu;
  if (!bcast && !iface->cfg.configured) {
    return kerr(KError::Inval);
  }

  uint8_t dst_mac[6]{};
  if (bcast) {
    std::memset(dst_mac, 0xff, 6);
  } else {
    uint32_t next_hop = dst_ip;
    bool const local = dst_ip == iface->cfg.addr ||
                       (dst_ip & 0xff000000u) == 0x7f000000u || is_lo_iface(*iface);
    if (!local &&
        (dst_ip & iface->cfg.netmask) !=
            (iface->cfg.addr & iface->cfg.netmask)) {
      if (iface->cfg.gateway == 0) {
        return kerr(KError::Inval);
      }
      next_hop = iface->cfg.gateway;
    }
    if (local) {
      iface->dev->mac(dst_mac);
    } else if (!arp_lookup(next_hop, dst_mac)) {
      /* Non-blocking: IRQ/nested TX must not delay. Caller retries (e.g. TCP
       * retransmit) after ARP reply fills the cache. */
      (void)send_arp_request(iface, next_hop);
      (void)timeout_ms;
      return kerr(KError::Again);
    }
  }

  std::array<uint8_t, kMaxFrame> frame{};
  size_t frame_len = 0;
  if (auto st = build_ipv4(iface, dst_mac, src_ip, dst_ip, proto, payload,
                           &frame, &frame_len);
      !st) {
    return st;
  }
  return send_ipv4_frame(iface, dst_ip, {frame.data(), frame_len});
}

void input(NetDevice* dev, std::span<const uint8_t> frame) {
  if (dev == nullptr || frame.size() < kEthHdr) {
    return;
  }
  IfaceState* iface = ensure_iface(dev);
  if (iface == nullptr) {
    return;
  }
  uint16_t type = be16(frame.data() + 12);
  uint8_t const* src_mac = frame.data() + 6;
  auto payload = frame.subspan(kEthHdr);
  if (type == kEthArp) {
    handle_arp(iface, payload);
  } else if (type == kEthIpv4) {
    handle_ipv4(iface, src_mac, payload);
  }
}

KStatus set_ifconfig(char const* ifname, IfConfig const& cfg) {
  NetDevice* dev = NetRegistry::find(ifname);
  if (dev == nullptr) {
    return kerr(KError::NotFound);
  }
  IfaceState* iface = ensure_iface(dev);
  if (iface == nullptr) {
    return kerr(KError::Nomem);
  }
  IrqSave lock;
  iface->cfg = cfg;
  iface->cfg.configured = (cfg.addr != 0);
  if (iface->cfg.configured) {
    uint8_t mac[6]{};
    dev->mac(mac);
    arp_learn(cfg.addr, mac);
  }
  return kok();
}

KStatus get_ifconfig(char const* ifname, IfConfig* out) {
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  IfaceState* iface = find_iface(ifname);
  if (iface == nullptr) {
    /* Device may exist but never seen by IPv4 yet. */
    NetDevice* dev = NetRegistry::find(ifname);
    if (dev == nullptr) {
      return kerr(KError::NotFound);
    }
    iface = ensure_iface(dev);
    if (iface == nullptr) {
      return kerr(KError::Nomem);
    }
  }
  IrqSave lock;
  *out = iface->cfg;
  return kok();
}

KStatus ping(uint32_t dst, uint32_t timeout_ms) {
  /* Prefer the iface that owns |dst|, else first configured. */
  IfaceState* iface = nullptr;
  for (IfaceState& i : g_ifaces) {
    if (i.dev != nullptr && i.cfg.configured && i.cfg.addr == dst) {
      iface = &i;
      break;
    }
  }
  if (iface == nullptr && (dst & 0xff000000u) == 0x7f000000u) {
    for (IfaceState& i : g_ifaces) {
      if (i.dev != nullptr && i.cfg.configured &&
          (i.cfg.addr & i.cfg.netmask) == (dst & i.cfg.netmask) &&
          (i.cfg.netmask & 0xff000000u) == 0xff000000u) {
        iface = &i;
        break;
      }
    }
  }
  if (iface == nullptr) {
    for (IfaceState& i : g_ifaces) {
      if (i.dev != nullptr && i.cfg.configured) {
        iface = &i;
        break;
      }
    }
  }
  if (iface == nullptr) {
    return kerr(KError::Inval);
  }

  uint32_t next_hop = dst;
  bool const local = dst == iface->cfg.addr ||
                     (dst & 0xff000000u) == 0x7f000000u ||
                     (iface->dev != nullptr &&
                      iface->dev->name() != nullptr &&
                      std::strcmp(iface->dev->name(), "lo") == 0);
  if (!local &&
      (dst & iface->cfg.netmask) != (iface->cfg.addr & iface->cfg.netmask)) {
    if (iface->cfg.gateway == 0) {
      return kerr(KError::Inval);
    }
    next_hop = iface->cfg.gateway;
  }

  uint8_t dst_mac[6]{};
  if (local) {
    iface->dev->mac(dst_mac);
  } else if (!resolve_mac(iface, next_hop, dst_mac,
                          timeout_ms > 0 ? timeout_ms : 1000u)) {
    return kerr(KError::Again);
  }

  std::array<uint8_t, 16> icmp{};
  icmp[0] = kIcmpEcho;
  put_be16(icmp.data() + 4, g_ping_id);
  g_ping_seq = static_cast<uint16_t>(g_ping_seq + 1);
  put_be16(icmp.data() + 6, g_ping_seq);
  /* 8 bytes payload */
  for (size_t i = 8; i < icmp.size(); i++) {
    icmp[i] = static_cast<uint8_t>('a' + (i - 8));
  }
  put_be16(icmp.data() + 2, 0);
  put_be16(icmp.data() + 2, ip_checksum(icmp));

  {
    IrqSave lock;
    g_ping_dst = dst;
    g_ping_waiting = true;
    g_ping_got_reply = false;
  }

  std::array<uint8_t, kMaxFrame> frame{};
  size_t frame_len = 0;
  if (auto st = build_ipv4(iface, dst_mac, 0, dst, kIpProtoIcmp, icmp, &frame,
                           &frame_len);
      !st) {
    g_ping_waiting = false;
    return st;
  }
  if (auto st = send_ipv4_frame(iface, dst, {frame.data(), frame_len}); !st) {
    g_ping_waiting = false;
    return st;
  }

  /* Local ping completes inside send_ipv4_frame via ICMP reply loopback. */
  if (g_ping_got_reply) {
    return kok();
  }

  uint64_t deadline =
      timer.monotonic_ns() + static_cast<uint64_t>(timeout_ms) * 1000000ull;
  while (timer.monotonic_ns() < deadline) {
    if (g_ping_got_reply) {
      return kok();
    }
    scheduler.delay(1);
  }
  g_ping_waiting = false;
  return kerr(KError::Again);
}

}  // namespace Ipv4
