#include "ipv6.h"

#include "inet.h"
#include "irqsave.h"
#include "sched.h"
#include "tcp.h"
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

struct AddrSlot {
  uint8_t addr[16]{};
  uint8_t prefix = 0;
  bool valid = false;
};

struct Iface {
  NetDevice* dev = nullptr;
  AddrSlot addrs[kAddrsPerIface]{};
  uint8_t gateway[16]{};
  bool has_gateway = false;
};

struct NdEntry {
  uint8_t ip[16]{};
  uint8_t mac[6]{};
  bool valid = false;
};

Iface g_ifaces[kMaxIfaces]{};
NdEntry g_nd[kNdEntries]{};

uint16_t g_ping_id = 1;
uint16_t g_ping_seq = 0;
uint8_t g_ping_dst[16]{};
bool g_ping_waiting = false;
bool g_ping_got_reply = false;

uint16_t be16(uint8_t const* p) {
  return static_cast<uint16_t>((p[0] << 8) | p[1]);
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

uint32_t be32(uint8_t const* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

uint32_t csum_add(uint32_t sum, uint8_t const* data, size_t len) {
  for (size_t i = 0; i + 1 < len; i += 2) {
    sum += (static_cast<uint16_t>(data[i]) << 8) | data[i + 1];
  }
  if ((len & 1u) != 0) {
    sum += static_cast<uint16_t>(data[len - 1]) << 8;
  }
  return sum;
}

uint16_t csum_fold(uint32_t sum) {
  while ((sum >> 16) != 0) {
    sum = (sum & 0xffffu) + (sum >> 16);
  }
  return static_cast<uint16_t>(~sum);
}

bool is_lo(Iface const* iface) {
  return iface != nullptr && iface->dev != nullptr &&
         iface->dev->name() != nullptr &&
         std::strcmp(iface->dev->name(), "lo") == 0;
}

bool prefix_match(uint8_t const addr[16], uint8_t const prefix[16],
                  uint8_t len) {
  if (len > 128) {
    return false;
  }
  unsigned const full = len / 8;
  unsigned const rem = len % 8;
  for (unsigned i = 0; i < full; i++) {
    if (addr[i] != prefix[i]) {
      return false;
    }
  }
  if (rem == 0) {
    return true;
  }
  uint8_t const mask = static_cast<uint8_t>(0xffu << (8 - rem));
  return (addr[full] & mask) == (prefix[full] & mask);
}

AddrSlot* find_slot(Iface* iface, uint8_t const addr[16]) {
  if (iface == nullptr) {
    return nullptr;
  }
  for (AddrSlot& s : iface->addrs) {
    if (s.valid && ip6_eq(s.addr, addr)) {
      return &s;
    }
  }
  return nullptr;
}

AddrSlot* add_slot(Iface* iface, uint8_t const addr[16], uint8_t prefix) {
  if (iface == nullptr || ip6_is_unspec(addr)) {
    return nullptr;
  }
  if (AddrSlot* existing = find_slot(iface, addr); existing != nullptr) {
    existing->prefix = prefix;
    return existing;
  }
  for (AddrSlot& s : iface->addrs) {
    if (!s.valid) {
      ip6_copy(s.addr, addr);
      s.prefix = prefix;
      s.valid = true;
      return &s;
    }
  }
  return nullptr;
}

void eui64(uint8_t const mac[6], uint8_t out[16]) {
  std::memset(out, 0, 16);
  out[0] = 0xfe;
  out[1] = 0x80;
  out[8] = static_cast<uint8_t>(mac[0] ^ 0x02);
  out[9] = mac[1];
  out[10] = mac[2];
  out[11] = 0xff;
  out[12] = 0xfe;
  out[13] = mac[3];
  out[14] = mac[4];
  out[15] = mac[5];
}

void solicited_node(uint8_t const target[16], uint8_t out[16]) {
  std::memset(out, 0, 16);
  out[0] = 0xff;
  out[1] = 0x02;
  out[11] = 0x01;
  out[12] = 0xff;
  out[13] = target[13];
  out[14] = target[14];
  out[15] = target[15];
}

void mac_multicast(uint8_t const dst[16], uint8_t mac[6]) {
  mac[0] = 0x33;
  mac[1] = 0x33;
  mac[2] = dst[12];
  mac[3] = dst[13];
  mac[4] = dst[14];
  mac[5] = dst[15];
}

void nd_learn(uint8_t const ip[16], uint8_t const mac[6]) {
  if (ip6_is_unspec(ip) || ip6_is_multicast(ip)) {
    return;
  }
  for (NdEntry& e : g_nd) {
    if (e.valid && ip6_eq(e.ip, ip)) {
      std::memcpy(e.mac, mac, 6);
      return;
    }
  }
  for (NdEntry& e : g_nd) {
    if (!e.valid) {
      ip6_copy(e.ip, ip);
      std::memcpy(e.mac, mac, 6);
      e.valid = true;
      return;
    }
  }
  ip6_copy(g_nd[0].ip, ip);
  std::memcpy(g_nd[0].mac, mac, 6);
  g_nd[0].valid = true;
}

bool nd_lookup(uint8_t const ip[16], uint8_t mac[6]) {
  for (NdEntry const& e : g_nd) {
    if (e.valid && ip6_eq(e.ip, ip)) {
      std::memcpy(mac, e.mac, 6);
      return true;
    }
  }
  return false;
}

Iface* find_iface(NetDevice* dev) {
  for (Iface& i : g_ifaces) {
    if (i.dev == dev) {
      return &i;
    }
  }
  return nullptr;
}

Iface* find_iface(char const* name) {
  if (name == nullptr) {
    return nullptr;
  }
  for (Iface& i : g_ifaces) {
    if (i.dev != nullptr && i.dev->name() != nullptr &&
        std::strcmp(i.dev->name(), name) == 0) {
      return &i;
    }
  }
  return nullptr;
}

void ensure_link_local(Iface* iface) {
  if (iface == nullptr || iface->dev == nullptr || is_lo(iface)) {
    return;
  }
  for (AddrSlot const& s : iface->addrs) {
    if (s.valid && ip6_is_linklocal(s.addr)) {
      return;
    }
  }
  uint8_t mac[6]{};
  iface->dev->mac(mac);
  uint8_t addr[16]{};
  eui64(mac, addr);
  (void)add_slot(iface, addr, 64);
  nd_learn(addr, mac);
}

Iface* ensure_iface(NetDevice* dev) {
  if (dev == nullptr) {
    return nullptr;
  }
  if (Iface* existing = find_iface(dev); existing != nullptr) {
    ensure_link_local(existing);
    return existing;
  }
  for (Iface& i : g_ifaces) {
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

AddrSlot* global_slot(Iface* iface) {
  if (iface == nullptr) {
    return nullptr;
  }
  for (AddrSlot& s : iface->addrs) {
    if (s.valid && !ip6_is_linklocal(s.addr) && !ip6_is_loopback(s.addr)) {
      return &s;
    }
  }
  return nullptr;
}

AddrSlot* link_slot(Iface* iface) {
  if (iface == nullptr) {
    return nullptr;
  }
  for (AddrSlot& s : iface->addrs) {
    if (s.valid && ip6_is_linklocal(s.addr)) {
      return &s;
    }
  }
  return nullptr;
}

bool owns(Iface* iface, uint8_t const addr[16]) {
  if (ip6_is_loopback(addr) && is_lo(iface)) {
    return find_slot(iface, addr) != nullptr;
  }
  return find_slot(iface, addr) != nullptr;
}

bool for_us(Iface* iface, uint8_t const dst[16]) {
  if (iface == nullptr) {
    return false;
  }
  if (owns(iface, dst)) {
    return true;
  }
  /* All-nodes and our solicited-node multicast. */
  if (dst[0] == 0xff && dst[1] == 0x02) {
    bool all_nodes = true;
    for (int i = 2; i < 15; i++) {
      if (dst[i] != 0) {
        all_nodes = false;
      }
    }
    if (all_nodes && dst[15] == 1) {
      return true;
    }
    if (dst[11] == 0x01 && dst[12] == 0xff) {
      for (AddrSlot const& s : iface->addrs) {
        if (s.valid && s.addr[13] == dst[13] && s.addr[14] == dst[14] &&
            s.addr[15] == dst[15]) {
          return true;
        }
      }
    }
  }
  return false;
}

Iface* pick_iface(uint8_t const dst[16]) {
  if (ip6_is_loopback(dst)) {
    for (Iface& i : g_ifaces) {
      if (is_lo(&i) && find_slot(&i, dst) != nullptr) {
        return &i;
      }
    }
  }
  for (Iface& i : g_ifaces) {
    if (i.dev != nullptr && owns(&i, dst)) {
      return &i;
    }
  }
  if (ip6_is_linklocal(dst) || ip6_is_multicast(dst)) {
    for (Iface& i : g_ifaces) {
      if (i.dev != nullptr && !is_lo(&i) && link_slot(&i) != nullptr) {
        return &i;
      }
    }
  }
  for (Iface& i : g_ifaces) {
    if (i.dev == nullptr) {
      continue;
    }
    for (AddrSlot const& s : i.addrs) {
      if (s.valid && !ip6_is_linklocal(s.addr) &&
          prefix_match(dst, s.addr, s.prefix)) {
        return &i;
      }
    }
  }
  for (Iface& i : g_ifaces) {
    if (i.dev != nullptr && !is_lo(&i) && i.has_gateway) {
      return &i;
    }
  }
  return nullptr;
}

uint8_t const* select_src(Iface* iface, uint8_t const dst[16]) {
  if (iface == nullptr) {
    return nullptr;
  }
  if (ip6_is_loopback(dst)) {
    for (AddrSlot const& s : iface->addrs) {
      if (s.valid && ip6_is_loopback(s.addr)) {
        return s.addr;
      }
    }
  }
  if (ip6_is_linklocal(dst) || (ip6_is_multicast(dst) && dst[1] == 0x02)) {
    if (AddrSlot* s = link_slot(iface); s != nullptr) {
      return s->addr;
    }
  }
  if (AddrSlot* g = global_slot(iface); g != nullptr) {
    return g->addr;
  }
  if (AddrSlot* s = link_slot(iface); s != nullptr) {
    return s->addr;
  }
  for (AddrSlot const& s : iface->addrs) {
    if (s.valid) {
      return s.addr;
    }
  }
  return nullptr;
}

KStatus transmit_raw(NetDevice* dev, std::span<uint8_t const> frame) {
  if (dev == nullptr) {
    return kerr(KError::Inval);
  }
  return dev->transmit(frame);
}

void handle_packet(Iface* iface, uint8_t const src_mac[6],
                   std::span<uint8_t const> packet);

constexpr size_t kIpv6Mtu = 1500;
constexpr size_t kFragHdr = 8;
/* Largest multiple of 8 that fits in one fragment (MTU - IP - frag header). */
constexpr size_t kFragChunk = ((kIpv6Mtu - kIp6Hdr - kFragHdr) / 8) * 8;
constexpr size_t kReasmMax = 8192;
constexpr int kReasmSlots = 2;

uint32_t g_frag_id = 1;

/* Trivial so BSS zeroes it. Global constructors do not run. */
struct Reasm {
  bool used;
  uint8_t src[16];
  uint8_t dst[16];
  uint32_t id;
  uint8_t proto;
  uint8_t data[kReasmMax];
  uint8_t have[kReasmMax];
  uint32_t total;
  bool saw_last;
};

Reasm g_reasm[kReasmSlots]{};

KStatus send_on(Iface* iface, uint8_t const dst_mac[6], uint8_t const src[16],
                uint8_t const dst[16], uint8_t proto, uint8_t hop,
                std::span<uint8_t const> payload, bool local);

/* Split |payload| into fragment-header packets. The MTU is 1500 on every
 * interface, including lo, so a loopback datagram exercises reassembly. */
KStatus send_fragments(Iface* iface, uint8_t const dst_mac[6],
                       uint8_t const src[16], uint8_t const dst[16],
                       uint8_t proto, uint8_t hop,
                       std::span<uint8_t const> payload, bool local) {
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
    uint8_t frag[kFragHdr + kFragChunk];
    frag[0] = proto;
    frag[1] = 0;
    uint16_t const word = static_cast<uint16_t>(((off / 8) << 3) | (more ? 1u : 0u));
    put_be16(frag + 2, word);
    put_be32(frag + 4, id);
    if (chunk > 0) {
      std::memcpy(frag + kFragHdr, payload.data() + off, chunk);
    }
    if (auto st = send_on(iface, dst_mac, src, dst, 44, hop,
                          {frag, kFragHdr + chunk}, local);
        !st) {
      return st;
    }
    off += chunk;
  }
  return kok();
}

KStatus send_on(Iface* iface, uint8_t const dst_mac[6], uint8_t const src[16],
                uint8_t const dst[16], uint8_t proto, uint8_t hop,
                std::span<uint8_t const> payload, bool local) {
  if (iface == nullptr || iface->dev == nullptr) {
    return kerr(KError::Inval);
  }
  if (proto != 44 && kIp6Hdr + payload.size() > kIpv6Mtu) {
    return send_fragments(iface, dst_mac, src, dst, proto, hop, payload, local);
  }
  if (kEthHdr + kIp6Hdr + payload.size() > kMaxFrame) {
    return kerr(KError::Inval);
  }
  std::array<uint8_t, kMaxFrame> frame{};
  std::memcpy(frame.data(), dst_mac, 6);
  iface->dev->mac(frame.data() + 6);
  put_be16(frame.data() + 12, Ipv6::kEthIpv6);
  uint8_t* ip = frame.data() + kEthHdr;
  ip[0] = 0x60;
  put_be16(ip + 4, static_cast<uint16_t>(payload.size()));
  ip[6] = proto;
  ip[7] = hop;
  std::memcpy(ip + 8, src, 16);
  std::memcpy(ip + 24, dst, 16);
  if (!payload.empty()) {
    std::memcpy(ip + kIp6Hdr, payload.data(), payload.size());
  }
  size_t const frame_len = kEthHdr + kIp6Hdr + payload.size();
  if (local || is_lo(iface) || owns(iface, dst)) {
    uint8_t mac[6]{};
    iface->dev->mac(mac);
    handle_packet(iface, mac, {ip, kIp6Hdr + payload.size()});
    return kok();
  }
  return transmit_raw(iface->dev, {frame.data(), frame_len});
}

KStatus send_ns(Iface* iface, uint8_t const target[16]) {
  uint8_t const* src = nullptr;
  if (ip6_is_linklocal(target)) {
    if (AddrSlot* s = link_slot(iface); s != nullptr) {
      src = s->addr;
    }
  }
  if (src == nullptr) {
    src = select_src(iface, target);
  }
  if (src == nullptr) {
    return kerr(KError::Inval);
  }
  uint8_t dst[16]{};
  solicited_node(target, dst);
  uint8_t body[32]{};
  body[0] = kIcmpNs;
  std::memcpy(body + 8, target, 16);
  body[24] = 1;
  body[25] = 1;
  iface->dev->mac(body + 26);
  put_be16(body + 2, 0);
  put_be16(body + 2, Ipv6::upper_checksum(src, dst, kProtoIcmp6, body));
  uint8_t mac[6]{};
  mac_multicast(dst, mac);
  return send_on(iface, mac, src, dst, kProtoIcmp6, kHopNdp, body, false);
}

bool resolve_neighbor(Iface* iface, uint8_t const next[16], uint8_t mac[6],
                      uint32_t timeout_ms) {
  if (nd_lookup(next, mac)) {
    return true;
  }
  (void)send_ns(iface, next);
  if (timeout_ms == 0) {
    return nd_lookup(next, mac);
  }
  uint64_t const deadline =
      timer.monotonic_ns() + static_cast<uint64_t>(timeout_ms) * 1000000ull;
  while (timer.monotonic_ns() < deadline) {
    if (nd_lookup(next, mac)) {
      return true;
    }
    scheduler.delay(1);
    (void)send_ns(iface, next);
  }
  return nd_lookup(next, mac);
}

void send_na(Iface* iface, uint8_t const dst_ip[16], uint8_t const dst_mac[6],
             uint8_t const target[16]) {
  uint8_t body[32]{};
  body[0] = kIcmpNa;
  body[4] = 0x60; /* solicited + override */
  std::memcpy(body + 8, target, 16);
  body[24] = 2;
  body[25] = 1;
  iface->dev->mac(body + 26);
  uint8_t const* src = target;
  put_be16(body + 2, 0);
  put_be16(body + 2, Ipv6::upper_checksum(src, dst_ip, kProtoIcmp6, body));
  (void)send_on(iface, dst_mac, src, dst_ip, kProtoIcmp6, kHopNdp, body, false);
}

void apply_prefix(Iface* iface, uint8_t const prefix[16], uint8_t len) {
  if (iface == nullptr || is_lo(iface) || len == 0 || len > 64) {
    return;
  }
  if (global_slot(iface) != nullptr) {
    return;
  }
  uint8_t mac[6]{};
  iface->dev->mac(mac);
  uint8_t addr[16]{};
  eui64(mac, addr);
  unsigned const full = len / 8;
  for (unsigned i = 0; i < full && i < 8; i++) {
    addr[i] = prefix[i];
  }
  if ((len % 8) != 0 && full < 8) {
    uint8_t const mask = static_cast<uint8_t>(0xffu << (8 - (len % 8)));
    addr[full] = static_cast<uint8_t>((prefix[full] & mask) | (addr[full] & ~mask));
  }
  if (add_slot(iface, addr, len) != nullptr) {
    nd_learn(addr, mac);
  }
}

void handle_ra(Iface* iface, uint8_t const src_ip[16],
               std::span<uint8_t const> icmp) {
  if (icmp.size() < 16 || is_lo(iface)) {
    return;
  }
  if (ip6_is_linklocal(src_ip) && !iface->has_gateway) {
    ip6_copy(iface->gateway, src_ip);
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
        apply_prefix(iface, icmp.data() + off + 16, plen);
      }
    }
    off += opt_len;
  }
}

void handle_icmp(Iface* iface, uint8_t const src_mac[6], uint8_t const src[16],
                 uint8_t const dst[16], std::span<uint8_t const> icmp) {
  if (icmp.size() < 4) {
    return;
  }
  uint16_t saved = be16(icmp.data() + 2);
  std::array<uint8_t, 1500> tmp{};
  if (icmp.size() > tmp.size()) {
    return;
  }
  std::memcpy(tmp.data(), icmp.data(), icmp.size());
  put_be16(tmp.data() + 2, 0);
  uint16_t const sum =
      Ipv6::upper_checksum(src, dst, kProtoIcmp6, {tmp.data(), icmp.size()});
  if (sum != saved && !(sum == 0 && saved == 0xffff)) {
    return;
  }
  uint8_t const type = icmp[0];
  if (type == kIcmpEcho && for_us(iface, dst) && !ip6_is_multicast(dst)) {
    if (kIp6Hdr + icmp.size() > 1500) {
      return;
    }
    std::memcpy(tmp.data(), icmp.data(), icmp.size());
    tmp[0] = kIcmpEchoReply;
    put_be16(tmp.data() + 2, 0);
    put_be16(tmp.data() + 2,
             Ipv6::upper_checksum(dst, src, kProtoIcmp6, {tmp.data(), icmp.size()}));
    uint8_t const* reply_src = owns(iface, dst) ? dst : select_src(iface, src);
    if (reply_src == nullptr) {
      return;
    }
    bool const reply_local =
        ip6_is_loopback(src) || owns(iface, src) || is_lo(iface);
    (void)send_on(iface, src_mac, reply_src, src, kProtoIcmp6, kHopDefault,
                  {tmp.data(), icmp.size()}, reply_local);
    return;
  }
  if (type == kIcmpEchoReply && g_ping_waiting && ip6_eq(src, g_ping_dst) &&
      icmp.size() >= 8 && be16(icmp.data() + 4) == g_ping_id &&
      be16(icmp.data() + 6) == g_ping_seq) {
    g_ping_got_reply = true;
    return;
  }
  if (type == kIcmpNs && icmp.size() >= 24 && for_us(iface, dst)) {
    uint8_t const* target = icmp.data() + 8;
    if (owns(iface, target)) {
      send_na(iface, src, src_mac, target);
    }
    return;
  }
  if (type == kIcmpNa && icmp.size() >= 24) {
    nd_learn(icmp.data() + 8, src_mac);
    if (icmp.size() >= 32 && icmp[24] == 2 && icmp[25] == 1) {
      nd_learn(icmp.data() + 8, icmp.data() + 26);
    }
    return;
  }
  if (type == kIcmpRa) {
    handle_ra(iface, src, icmp);
  }
}

void deliver_upper(Iface* iface, uint8_t const src_mac[6], uint8_t const* src,
                   uint8_t const* dst, uint8_t next, uint8_t hop,
                   std::span<uint8_t const> rest) {
  bool const mine = for_us(iface, dst);
  if (!mine && !ip6_is_multicast(dst)) {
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
    Udp::input6(src, dst, rest);
  } else if (next == kProtoTcp && mine && rest.size() >= 20) {
    Tcp::input6(src, dst, rest);
  }
}

void reassemble(Iface* iface, uint8_t const src_mac[6], uint8_t const* src,
                uint8_t const* dst, uint8_t hop, std::span<uint8_t const> rest) {
  if (rest.size() < kFragHdr) {
    return;
  }
  uint8_t const proto = rest[0];
  uint16_t const word = be16(rest.data() + 2);
  uint32_t const id = be32(rest.data() + 4);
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
    if (s.used && s.id == id && ip6_eq(s.src, src) && ip6_eq(s.dst, dst)) {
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
    *slot = {};
  }
  if (!slot->used) {
    slot->used = true;
    ip6_copy(slot->src, src);
    ip6_copy(slot->dst, dst);
    slot->id = id;
    slot->proto = proto;
  } else if (slot->proto != proto) {
    return;
  }
  if (piece.size() > 0) {
    std::memcpy(slot->data + off, piece.data(), piece.size());
    for (size_t i = 0; i < piece.size(); i++) {
      slot->have[off + i] = 1;
    }
  }
  if (!more) {
    if (slot->saw_last && slot->total != off + piece.size()) {
      *slot = {};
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
  uint8_t src_copy[16];
  uint8_t dst_copy[16];
  ip6_copy(src_copy, slot->src);
  ip6_copy(dst_copy, slot->dst);
  uint8_t const done_proto = slot->proto;
  uint32_t const total = slot->total;
  deliver_upper(iface, src_mac, src_copy, dst_copy, done_proto, hop,
                {slot->data, total});
  *slot = {};
}

void handle_packet(Iface* iface, uint8_t const src_mac[6],
                   std::span<uint8_t const> packet) {
  if (iface == nullptr || packet.size() < kIp6Hdr) {
    return;
  }
  if ((packet[0] >> 4) != 6) {
    return;
  }
  uint16_t plen = be16(packet.data() + 4);
  if (kIp6Hdr + plen > packet.size()) {
    return;
  }
  uint8_t next = packet[6];
  uint8_t hop = packet[7];
  uint8_t const* src = packet.data() + 8;
  uint8_t const* dst = packet.data() + 24;
  auto rest = packet.subspan(kIp6Hdr, plen);
  if (!ip6_is_multicast(src)) {
    nd_learn(src, src_mac);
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
    if (!for_us(iface, dst) || ip6_is_multicast(dst)) {
      return;
    }
    reassemble(iface, src_mac, src, dst, hop, rest);
    return;
  }
  deliver_upper(iface, src_mac, src, dst, next, hop, rest);
}

AddrSlot* preferred(Iface* iface) {
  if (AddrSlot* g = global_slot(iface); g != nullptr) {
    return g;
  }
  for (AddrSlot& s : iface->addrs) {
    if (s.valid && ip6_is_loopback(s.addr)) {
      return &s;
    }
  }
  return link_slot(iface);
}

}  // namespace

namespace Ipv6 {

uint16_t upper_checksum(uint8_t const src[16], uint8_t const dst[16],
                        uint8_t next, std::span<const uint8_t> data) {
  uint32_t sum = 0;
  sum = csum_add(sum, src, 16);
  sum = csum_add(sum, dst, 16);
  uint8_t lenb[4]{};
  put_be32(lenb, static_cast<uint32_t>(data.size()));
  sum = csum_add(sum, lenb, 4);
  uint8_t nh[4] = {0, 0, 0, next};
  sum = csum_add(sum, nh, 4);
  sum = csum_add(sum, data.data(), data.size());
  return csum_fold(sum);
}

void input(NetDevice* dev, uint8_t const src_mac[6],
           std::span<const uint8_t> packet) {
  Iface* iface = ensure_iface(dev);
  if (iface == nullptr) {
    return;
  }
  handle_packet(iface, src_mac, packet);
}

bool choose_source(uint8_t const dst[16], uint8_t src_out[16]) {
  Iface* iface = pick_iface(dst);
  uint8_t const* src = select_src(iface, dst);
  if (src == nullptr) {
    return false;
  }
  ip6_copy(src_out, src);
  return true;
}

KStatus send(uint8_t const src_in[16], uint8_t const dst[16], uint8_t proto,
             std::span<const uint8_t> payload) {
  Iface* iface = pick_iface(dst);
  if (iface == nullptr || iface->dev == nullptr) {
    return kerr(KError::Inval);
  }
  uint8_t src[16]{};
  if (src_in == nullptr || ip6_is_unspec(src_in)) {
    uint8_t const* picked = select_src(iface, dst);
    if (picked == nullptr) {
      return kerr(KError::Inval);
    }
    ip6_copy(src, picked);
  } else {
    ip6_copy(src, src_in);
  }
  bool const local = owns(iface, dst) || ip6_is_loopback(dst) || is_lo(iface);
  uint8_t dst_mac[6]{};
  if (local) {
    iface->dev->mac(dst_mac);
  } else if (ip6_is_multicast(dst)) {
    mac_multicast(dst, dst_mac);
  } else {
    uint8_t next[16]{};
    ip6_copy(next, dst);
    bool on_link = ip6_is_linklocal(dst);
    if (!on_link) {
      for (AddrSlot const& s : iface->addrs) {
        if (s.valid && prefix_match(dst, s.addr, s.prefix)) {
          on_link = true;
          break;
        }
      }
    }
    if (!on_link) {
      if (!iface->has_gateway) {
        return kerr(KError::Inval);
      }
      ip6_copy(next, iface->gateway);
    }
    if (!nd_lookup(next, dst_mac)) {
      (void)send_ns(iface, next);
      return kerr(KError::Again);
    }
  }
  return send_on(iface, dst_mac, src, dst, proto, kHopDefault, payload, local);
}

KStatus ping(uint8_t const dst[16], uint32_t timeout_ms) {
  Iface* iface = pick_iface(dst);
  if (iface == nullptr) {
    return kerr(KError::Inval);
  }
  uint8_t const* src = select_src(iface, dst);
  if (src == nullptr) {
    return kerr(KError::Inval);
  }
  bool const local = owns(iface, dst) || ip6_is_loopback(dst) || is_lo(iface);
  uint8_t dst_mac[6]{};
  uint8_t next[16]{};
  ip6_copy(next, dst);
  if (!local) {
    bool on_link = ip6_is_linklocal(dst);
    if (!on_link) {
      for (AddrSlot const& s : iface->addrs) {
        if (s.valid && prefix_match(dst, s.addr, s.prefix)) {
          on_link = true;
          break;
        }
      }
    }
    if (!on_link) {
      if (!iface->has_gateway) {
        return kerr(KError::Inval);
      }
      ip6_copy(next, iface->gateway);
    }
    if (!resolve_neighbor(iface, next, dst_mac,
                          timeout_ms > 0 ? timeout_ms : 1000u)) {
      return kerr(KError::Again);
    }
  } else {
    iface->dev->mac(dst_mac);
  }

  std::array<uint8_t, 16> icmp{};
  icmp[0] = kIcmpEcho;
  g_ping_seq = static_cast<uint16_t>(g_ping_seq + 1);
  put_be16(icmp.data() + 4, g_ping_id);
  put_be16(icmp.data() + 6, g_ping_seq);
  for (size_t i = 8; i < icmp.size(); i++) {
    icmp[i] = static_cast<uint8_t>('a' + (i - 8));
  }
  put_be16(icmp.data() + 2, 0);
  put_be16(icmp.data() + 2, upper_checksum(src, dst, kProtoIcmp6, icmp));

  {
    IrqSave lock;
    ip6_copy(g_ping_dst, dst);
    g_ping_waiting = true;
    g_ping_got_reply = false;
  }
  if (auto st = send_on(iface, dst_mac, src, dst, kProtoIcmp6, kHopDefault, icmp,
                        local);
      !st) {
    g_ping_waiting = false;
    return st;
  }
  if (g_ping_got_reply) {
    g_ping_waiting = false;
    return kok();
  }
  uint64_t const deadline =
      timer.monotonic_ns() + static_cast<uint64_t>(timeout_ms) * 1000000ull;
  while (timer.monotonic_ns() < deadline) {
    if (g_ping_got_reply) {
      g_ping_waiting = false;
      return kok();
    }
    scheduler.delay(1);
  }
  g_ping_waiting = false;
  return kerr(KError::Again);
}

KStatus set_ifconfig(char const* ifname, IfConfig const& cfg) {
  NetDevice* dev = NetRegistry::find(ifname);
  if (dev == nullptr) {
    return kerr(KError::NotFound);
  }
  Iface* iface = ensure_iface(dev);
  if (iface == nullptr) {
    return kerr(KError::Nomem);
  }
  if (ip6_is_unspec(cfg.addr)) {
    return kerr(KError::Inval);
  }
  IrqSave lock;
  uint8_t prefix = cfg.prefix_len == 0 ? 64 : cfg.prefix_len;
  if (prefix > 128) {
    return kerr(KError::Inval);
  }
  if (ip6_is_loopback(cfg.addr)) {
    prefix = 128;
  }
  /* Replace the previous address of the same kind. */
  for (AddrSlot& s : iface->addrs) {
    if (!s.valid) {
      continue;
    }
    bool const same_kind =
        ip6_is_linklocal(s.addr) == ip6_is_linklocal(cfg.addr) &&
        ip6_is_loopback(s.addr) == ip6_is_loopback(cfg.addr);
    if (same_kind && !ip6_eq(s.addr, cfg.addr)) {
      s.valid = false;
    }
  }
  if (add_slot(iface, cfg.addr, prefix) == nullptr) {
    return kerr(KError::Nomem);
  }
  uint8_t mac[6]{};
  dev->mac(mac);
  nd_learn(cfg.addr, mac);
  if (cfg.has_gateway && !ip6_is_unspec(cfg.gateway)) {
    ip6_copy(iface->gateway, cfg.gateway);
    iface->has_gateway = true;
  }
  return kok();
}

KStatus get_ifconfig(char const* ifname, IfConfig* out) {
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  Iface* iface = find_iface(ifname);
  if (iface == nullptr) {
    NetDevice* dev = NetRegistry::find(ifname);
    if (dev == nullptr) {
      return kerr(KError::NotFound);
    }
    iface = ensure_iface(dev);
    if (iface == nullptr) {
      return kerr(KError::Nomem);
    }
  }
  *out = {};
  AddrSlot* slot = preferred(iface);
  if (slot == nullptr) {
    return kok();
  }
  ip6_copy(out->addr, slot->addr);
  out->prefix_len = slot->prefix;
  out->configured = true;
  if (iface->has_gateway) {
    ip6_copy(out->gateway, iface->gateway);
    out->has_gateway = true;
  }
  return kok();
}

KStatus configure_loopback() {
  IfConfig cfg{};
  cfg.addr[15] = 1;
  cfg.prefix_len = 128;
  cfg.configured = true;
  return set_ifconfig("lo", cfg);
}

}  // namespace Ipv6
