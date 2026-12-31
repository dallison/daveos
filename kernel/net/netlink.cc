#include "netlink.h"

#include "inet.h"
#include "ipv4.h"
#include "irqsave.h"
#include "net.h"
#include "poll.h"
#include "process.h"
#include "sched.h"
#include "uaccess.h"
#include "vfs.h"

#include <cstdio>
#include <cstring>
#include <new>

namespace {

constexpr int kEinval = 22;
constexpr int kEnodev = 19;
constexpr int kEopnotsupp = 95;
constexpr size_t kPorts = 32;
constexpr size_t kIfaces = 32;
constexpr size_t kDgram = 4096;
constexpr int kReps = 8;

struct PortSlot {
  uint32_t port;
  NlSock* sock;
};

PortSlot g_ports[kPorts];
uint32_t g_next = 1;
bool g_ready = false;

void ensure_table() {
  if (g_ready) {
    return;
  }
  /* Global constructors do not run. */
  std::memset(g_ports, 0, sizeof(g_ports));
  g_next = 1;
  g_ready = true;
}

void wake_one(Thread* t) {
  if (t != nullptr && t->state == THREAD_WAITING) {
    scheduler.wake(*t);
  }
}

void set_result(Thread* t, int64_t result) {
  if (t == nullptr) {
    return;
  }
  thread_complete_io(*t, result);
}

uint32_t align4(uint32_t n) { return (n + 3u) & ~3u; }

void store_be32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

uint32_t load_be32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

uint32_t mask_from_prefix(unsigned n) {
  if (n == 0) {
    return 0;
  }
  if (n >= 32) {
    return 0xffffffffu;
  }
  return 0xffffffffu << (32u - n);
}

unsigned prefix_of(uint32_t mask) {
  unsigned n = 0;
  for (int b = 31; b >= 0; --b) {
    if ((mask & (1u << b)) == 0) {
      break;
    }
    n++;
  }
  return n;
}

NlSock* find_port_locked(uint32_t port) {
  if (port == 0) {
    return nullptr;
  }
  for (const PortSlot& s : g_ports) {
    if (s.sock != nullptr && s.port == port) {
      return s.sock;
    }
  }
  return nullptr;
}

uint32_t alloc_port_locked() {
  for (size_t n = 0; n < kPorts; n++) {
    uint32_t cand = g_next;
    g_next++;
    if (g_next == 0) {
      g_next = 1;
    }
    if (find_port_locked(cand) == nullptr) {
      return cand;
    }
  }
  return 0;
}

bool register_locked(uint32_t port, NlSock* sock) {
  for (PortSlot& s : g_ports) {
    if (s.sock == nullptr) {
      s.port = port;
      s.sock = sock;
      return true;
    }
  }
  return false;
}

void unregister_locked(NlSock* sock) {
  for (PortSlot& s : g_ports) {
    if (s.sock == sock) {
      s.sock = nullptr;
      s.port = 0;
    }
  }
}

struct MsgBuf {
  uint8_t data[512]{};
  uint32_t len = 0;
  uint32_t cursor = 0;

  bool begin(uint16_t type, uint16_t flags, uint32_t seq, uint32_t pid) {
    std::memset(data, 0, sizeof(data));
    DaveNlMsgHdr h{};
    h.nlmsg_len = sizeof(h);
    h.nlmsg_type = type;
    h.nlmsg_flags = flags;
    h.nlmsg_seq = seq;
    h.nlmsg_pid = pid;
    std::memcpy(data, &h, sizeof(h));
    len = sizeof(h);
    cursor = sizeof(h);
    return true;
  }

  void patch_len() { std::memcpy(data, &len, sizeof(len)); }

  bool put_raw(const void* p, uint32_t n) {
    if (cursor + n > sizeof(data)) {
      return false;
    }
    if (n > 0 && p != nullptr) {
      std::memcpy(data + cursor, p, n);
    }
    cursor += n;
    len = cursor;
    patch_len();
    return true;
  }

  bool put_bytes(uint16_t type, const void* p, uint32_t n) {
    uint32_t start = align4(cursor);
    uint32_t raw = 4u + n;
    if (start + raw > sizeof(data)) {
      return false;
    }
    DaveNlAttr a{};
    a.nla_len = static_cast<uint16_t>(raw);
    a.nla_type = type;
    std::memcpy(data + start, &a, sizeof(a));
    if (n > 0 && p != nullptr) {
      std::memcpy(data + start + 4, p, n);
    }
    cursor = align4(start + raw);
    len = start + raw;
    patch_len();
    return true;
  }

  bool put_u32(uint16_t type, uint32_t v) { return put_bytes(type, &v, 4); }

  bool put_be(uint16_t type, uint32_t host) {
    uint8_t b[4];
    store_be32(b, host);
    return put_bytes(type, b, 4);
  }

  bool put_str(uint16_t type, const char* s) {
    if (s == nullptr) {
      s = "";
    }
    uint32_t n = static_cast<uint32_t>(std::strlen(s) + 1u);
    return put_bytes(type, s, n);
  }
};

struct Rep {
  std::unique_ptr<uint8_t[]> data;
  uint32_t len = 0;
};

struct Pack {
  Rep reps[kReps];
  int n = 0;
  std::unique_ptr<uint8_t[]> cur;
  uint32_t fill = 0;

  bool init() {
    cur.reset(new (std::nothrow) uint8_t[kDgram]);
    return static_cast<bool>(cur);
  }

  bool flush() {
    if (fill == 0) {
      return true;
    }
    if (n >= kReps || !cur) {
      return false;
    }
    reps[n].data.reset(new (std::nothrow) uint8_t[fill]);
    if (!reps[n].data) {
      return false;
    }
    std::memcpy(reps[n].data.get(), cur.get(), fill);
    reps[n].len = fill;
    n++;
    fill = 0;
    return true;
  }

  bool add(const uint8_t* msg, uint32_t len) {
    if (msg == nullptr || len < sizeof(DaveNlMsgHdr) || !cur) {
      return false;
    }
    uint32_t step = align4(len);
    if (step > kDgram) {
      return false;
    }
    if (fill + step > kDgram && !flush()) {
      return false;
    }
    std::memcpy(cur.get() + fill, msg, len);
    if (step > len) {
      std::memset(cur.get() + fill + len, 0, step - len);
    }
    fill += step;
    return true;
  }
};

bool next_attr(const uint8_t* msg, uint32_t msg_len, uint32_t* off,
               uint16_t* type, const uint8_t** data, uint16_t* dlen) {
  uint32_t o = align4(*off);
  if (o + 4 > msg_len) {
    return false;
  }
  uint16_t alen = 0;
  uint16_t atype = 0;
  std::memcpy(&alen, msg + o, sizeof(alen));
  std::memcpy(&atype, msg + o + 2, sizeof(atype));
  if (alen < 4 || static_cast<uint32_t>(alen) > msg_len - o) {
    return false;
  }
  *type = static_cast<uint16_t>(atype & 0x3fffu);
  *data = msg + o + 4;
  *dlen = static_cast<uint16_t>(alen - 4);
  *off = o + alen;
  return true;
}

bool find_attr(const uint8_t* msg, uint32_t msg_len, uint32_t start,
               uint16_t want, const uint8_t** data, uint16_t* dlen) {
  uint32_t off = start;
  for (;;) {
    uint16_t type = 0;
    uint16_t n = 0;
    const uint8_t* p = nullptr;
    uint32_t prev = off;
    if (!next_attr(msg, msg_len, &off, &type, &p, &n)) {
      return false;
    }
    if (off <= prev) {
      return false;
    }
    if (type == want) {
      *data = p;
      *dlen = n;
      return true;
    }
  }
}

void copy_name(char* dst, size_t dst_len, const uint8_t* p, uint16_t n) {
  if (dst_len == 0) {
    return;
  }
  size_t c = n;
  if (c >= dst_len) {
    c = dst_len - 1;
  }
  std::memset(dst, 0, dst_len);
  if (c > 0 && p != nullptr) {
    std::memcpy(dst, p, c);
  }
  dst[dst_len - 1] = '\0';
}

struct IfSnap {
  int index = 0;
  char name[16]{};
  uint8_t mac[6]{};
  bool loopback = false;
  Ipv4::IfConfig cfg{};
};

int collect_ifaces(IfSnap* out, int max) {
  int n = 0;
  size_t count = NetRegistry::count();
  for (size_t i = 0; i < count && n < max; i++) {
    NetDevice* dev = NetRegistry::at(i);
    if (dev == nullptr || dev->name() == nullptr || dev->name()[0] == '\0') {
      continue;
    }
    IfSnap& s = out[n];
    s = {};
    s.index = static_cast<int>(i) + 1;
    size_t k = 0;
    for (; k < sizeof(s.name) - 1 && dev->name()[k] != '\0'; k++) {
      s.name[k] = dev->name()[k];
    }
    s.name[k] = '\0';
    dev->mac(s.mac);
    s.loopback = std::strcmp(s.name, "lo") == 0;
    if (auto st = Ipv4::get_ifconfig(s.name, &s.cfg); !st) {
      s.cfg = {};
    }
    n++;
  }
  return n;
}

const IfSnap* find_snap(const IfSnap* snaps, int n, int index,
                        const char* name) {
  if (index > 0) {
    for (int i = 0; i < n; i++) {
      if (snaps[i].index == index) {
        return &snaps[i];
      }
    }
    return nullptr;
  }
  if (name != nullptr && name[0] != '\0') {
    for (int i = 0; i < n; i++) {
      if (std::strcmp(snaps[i].name, name) == 0) {
        return &snaps[i];
      }
    }
  }
  return nullptr;
}

bool emit_err(Pack* pack, int err, const DaveNlMsgHdr& req, uint32_t pid) {
  MsgBuf b;
  if (!b.begin(DAVEOS_NLMSG_ERROR, 0, req.nlmsg_seq, pid)) {
    return false;
  }
  int32_t e = err;
  if (!b.put_raw(&e, sizeof(e)) || !b.put_raw(&req, sizeof(req))) {
    return false;
  }
  return pack->add(b.data, b.len);
}

bool emit_done(Pack* pack, uint32_t seq, uint32_t pid) {
  MsgBuf b;
  if (!b.begin(DAVEOS_NLMSG_DONE, DAVEOS_NLM_F_MULTI, seq, pid)) {
    return false;
  }
  int32_t z = 0;
  if (!b.put_raw(&z, sizeof(z))) {
    return false;
  }
  return pack->add(b.data, b.len);
}

uint32_t link_flags(const IfSnap& s) {
  uint32_t f = s.loopback ? DAVEOS_IFF_LOOPBACK
                          : (DAVEOS_IFF_BROADCAST | DAVEOS_IFF_MULTICAST);
  if (s.cfg.configured) {
    f |= DAVEOS_IFF_UP | DAVEOS_IFF_RUNNING;
  }
  return f;
}

bool emit_link(Pack* pack, const IfSnap& s, uint32_t seq, uint32_t pid,
               bool multi) {
  MsgBuf b;
  uint16_t fl = multi ? DAVEOS_NLM_F_MULTI : 0;
  if (!b.begin(DAVEOS_RTM_NEWLINK, fl, seq, pid)) {
    return false;
  }
  DaveIfInfoMsg ifi{};
  ifi.ifi_family = static_cast<uint8_t>(DAVEOS_AF_UNSPEC);
  ifi.ifi_type = s.loopback ? DAVEOS_ARPHRD_LOOPBACK : DAVEOS_ARPHRD_ETHER;
  ifi.ifi_index = s.index;
  ifi.ifi_flags = link_flags(s);
  ifi.ifi_change = 0xffffffffu;
  if (!b.put_raw(&ifi, sizeof(ifi)) || !b.put_str(DAVEOS_IFLA_IFNAME, s.name) ||
      !b.put_bytes(DAVEOS_IFLA_ADDRESS, s.mac, 6)) {
    return false;
  }
  if (!s.loopback) {
    uint8_t bc[6];
    std::memset(bc, 0xff, sizeof(bc));
    if (!b.put_bytes(DAVEOS_IFLA_BROADCAST, bc, 6)) {
      return false;
    }
  }
  uint32_t mtu = s.loopback ? 65536u : 1500u;
  uint8_t oper = s.cfg.configured ? DAVEOS_IF_OPER_UP : DAVEOS_IF_OPER_DOWN;
  if (!b.put_u32(DAVEOS_IFLA_MTU, mtu) ||
      !b.put_bytes(DAVEOS_IFLA_OPERSTATE, &oper, 1)) {
    return false;
  }
  return pack->add(b.data, b.len);
}

bool emit_addr(Pack* pack, const IfSnap& s, uint32_t seq, uint32_t pid,
               bool multi) {
  if (!s.cfg.configured || s.cfg.addr == 0) {
    return true;
  }
  MsgBuf b;
  uint16_t fl = multi ? DAVEOS_NLM_F_MULTI : 0;
  if (!b.begin(DAVEOS_RTM_NEWADDR, fl, seq, pid)) {
    return false;
  }
  DaveIfAddrMsg ifa{};
  ifa.ifa_family = static_cast<uint8_t>(DAVEOS_AF_INET);
  ifa.ifa_prefixlen = static_cast<uint8_t>(prefix_of(s.cfg.netmask));
  ifa.ifa_scope =
      s.loopback ? DAVEOS_RT_SCOPE_HOST : DAVEOS_RT_SCOPE_UNIVERSE;
  ifa.ifa_index = static_cast<uint32_t>(s.index);
  if (!b.put_raw(&ifa, sizeof(ifa)) ||
      !b.put_be(DAVEOS_IFA_ADDRESS, s.cfg.addr) ||
      !b.put_be(DAVEOS_IFA_LOCAL, s.cfg.addr) ||
      !b.put_str(DAVEOS_IFA_LABEL, s.name)) {
    return false;
  }
  if (!s.loopback && ifa.ifa_prefixlen < 32) {
    uint32_t bcast = s.cfg.addr | ~s.cfg.netmask;
    if (!b.put_be(DAVEOS_IFA_BROADCAST, bcast)) {
      return false;
    }
  }
  return pack->add(b.data, b.len);
}

bool emit_route(Pack* pack, const DaveRtMsg& rtm, uint32_t dst, bool has_dst,
                uint32_t gw, bool has_gw, uint32_t prefsrc, uint32_t oif,
                uint32_t seq, uint32_t pid) {
  MsgBuf b;
  if (!b.begin(DAVEOS_RTM_NEWROUTE, DAVEOS_NLM_F_MULTI, seq, pid)) {
    return false;
  }
  if (!b.put_raw(&rtm, sizeof(rtm))) {
    return false;
  }
  if (has_dst && !b.put_be(DAVEOS_RTA_DST, dst)) {
    return false;
  }
  if (has_gw && !b.put_be(DAVEOS_RTA_GATEWAY, gw)) {
    return false;
  }
  if (prefsrc != 0 && !b.put_be(DAVEOS_RTA_PREFSRC, prefsrc)) {
    return false;
  }
  if (!b.put_u32(DAVEOS_RTA_OIF, oif)) {
    return false;
  }
  return pack->add(b.data, b.len);
}

bool emit_iface_routes(Pack* pack, const IfSnap& s, uint32_t seq, uint32_t pid) {
  if (!s.cfg.configured || s.cfg.addr == 0) {
    return true;
  }
  unsigned prefix = prefix_of(s.cfg.netmask);
  DaveRtMsg local{};
  local.rtm_family = static_cast<uint8_t>(DAVEOS_AF_INET);
  local.rtm_dst_len = 32;
  local.rtm_table = DAVEOS_RT_TABLE_MAIN;
  local.rtm_protocol = DAVEOS_RTPROT_KERNEL;
  local.rtm_scope = DAVEOS_RT_SCOPE_HOST;
  local.rtm_type = DAVEOS_RTN_LOCAL;
  if (!emit_route(pack, local, s.cfg.addr, true, 0, false, s.cfg.addr,
                  static_cast<uint32_t>(s.index), seq, pid)) {
    return false;
  }
  if (prefix > 0 && prefix < 32) {
    DaveRtMsg link = local;
    link.rtm_dst_len = static_cast<uint8_t>(prefix);
    link.rtm_scope = DAVEOS_RT_SCOPE_LINK;
    link.rtm_type = DAVEOS_RTN_UNICAST;
    uint32_t net = s.cfg.addr & s.cfg.netmask;
    if (!emit_route(pack, link, net, true, 0, false, s.cfg.addr,
                    static_cast<uint32_t>(s.index), seq, pid)) {
      return false;
    }
  }
  if (s.cfg.gateway != 0) {
    DaveRtMsg def{};
    def.rtm_family = static_cast<uint8_t>(DAVEOS_AF_INET);
    def.rtm_dst_len = 0;
    def.rtm_table = DAVEOS_RT_TABLE_MAIN;
    def.rtm_protocol = DAVEOS_RTPROT_STATIC;
    def.rtm_scope = DAVEOS_RT_SCOPE_UNIVERSE;
    def.rtm_type = DAVEOS_RTN_UNICAST;
    if (!emit_route(pack, def, 0, false, s.cfg.gateway, true, s.cfg.addr,
                    static_cast<uint32_t>(s.index), seq, pid)) {
      return false;
    }
  }
  return true;
}

const IfSnap* route_iface(const IfSnap* snaps, int n, int oif) {
  if (oif > 0) {
    return find_snap(snaps, n, oif, nullptr);
  }
  const IfSnap* any = nullptr;
  for (int i = 0; i < n; i++) {
    if (!snaps[i].cfg.configured) {
      continue;
    }
    if (!snaps[i].loopback) {
      return &snaps[i];
    }
    if (any == nullptr) {
      any = &snaps[i];
    }
  }
  return any;
}

bool handle_one(uint32_t pid, const uint8_t* msg, uint32_t msg_len, Pack* pack) {
  DaveNlMsgHdr hdr{};
  std::memcpy(&hdr, msg, sizeof(hdr));
  if ((hdr.nlmsg_flags & DAVEOS_NLM_F_REQUEST) == 0) {
    return emit_err(pack, -kEinval, hdr, pid);
  }
  bool dump = (hdr.nlmsg_flags & DAVEOS_NLM_F_ROOT) != 0;
  bool ack = (hdr.nlmsg_flags & DAVEOS_NLM_F_ACK) != 0;
  IfSnap snaps[kIfaces];
  int nsnaps = collect_ifaces(snaps, static_cast<int>(kIfaces));

  auto finish_ok = [&]() -> bool {
    if (ack) {
      return emit_err(pack, 0, hdr, pid);
    }
    return true;
  };

  switch (hdr.nlmsg_type) {
    case DAVEOS_RTM_GETLINK: {
      if (dump) {
        for (int i = 0; i < nsnaps; i++) {
          if (!emit_link(pack, snaps[i], hdr.nlmsg_seq, pid, true)) {
            return false;
          }
        }
        return emit_done(pack, hdr.nlmsg_seq, pid) && finish_ok();
      }
      int index = 0;
      char name[16]{};
      if (msg_len >= sizeof(hdr) + sizeof(DaveIfInfoMsg)) {
        DaveIfInfoMsg ifi{};
        std::memcpy(&ifi, msg + sizeof(hdr), sizeof(ifi));
        index = ifi.ifi_index;
        const uint8_t* p = nullptr;
        uint16_t n = 0;
        if (find_attr(msg, msg_len, sizeof(hdr) + sizeof(ifi),
                      DAVEOS_IFLA_IFNAME, &p, &n)) {
          copy_name(name, sizeof(name), p, n);
        }
      }
      const IfSnap* s = find_snap(snaps, nsnaps, index, name);
      if (s == nullptr) {
        return emit_err(pack, -kEnodev, hdr, pid);
      }
      return emit_link(pack, *s, hdr.nlmsg_seq, pid, false) && finish_ok();
    }
    case DAVEOS_RTM_GETADDR: {
      if (dump) {
        for (int i = 0; i < nsnaps; i++) {
          if (!emit_addr(pack, snaps[i], hdr.nlmsg_seq, pid, true)) {
            return false;
          }
        }
        return emit_done(pack, hdr.nlmsg_seq, pid) && finish_ok();
      }
      int index = 0;
      if (msg_len >= sizeof(hdr) + sizeof(DaveIfAddrMsg)) {
        DaveIfAddrMsg ifa{};
        std::memcpy(&ifa, msg + sizeof(hdr), sizeof(ifa));
        index = static_cast<int>(ifa.ifa_index);
      }
      const IfSnap* s = find_snap(snaps, nsnaps, index, nullptr);
      if (s == nullptr || !s->cfg.configured) {
        return emit_err(pack, -kEnodev, hdr, pid);
      }
      return emit_addr(pack, *s, hdr.nlmsg_seq, pid, false) && finish_ok();
    }
    case DAVEOS_RTM_GETROUTE: {
      if (!dump) {
        return emit_err(pack, -kEopnotsupp, hdr, pid);
      }
      for (int i = 0; i < nsnaps; i++) {
        if (!emit_iface_routes(pack, snaps[i], hdr.nlmsg_seq, pid)) {
          return false;
        }
      }
      return emit_done(pack, hdr.nlmsg_seq, pid) && finish_ok();
    }
    case DAVEOS_RTM_NEWADDR:
    case DAVEOS_RTM_DELADDR: {
      if (msg_len < sizeof(hdr) + sizeof(DaveIfAddrMsg)) {
        return emit_err(pack, -kEinval, hdr, pid);
      }
      DaveIfAddrMsg ifa{};
      std::memcpy(&ifa, msg + sizeof(hdr), sizeof(ifa));
      if (ifa.ifa_family != DAVEOS_AF_INET && ifa.ifa_family != DAVEOS_AF_UNSPEC) {
        return emit_err(pack, -kEinval, hdr, pid);
      }
      char name[16]{};
      const uint8_t* p = nullptr;
      uint16_t n = 0;
      uint32_t start = sizeof(hdr) + sizeof(ifa);
      if (find_attr(msg, msg_len, start, DAVEOS_IFA_LABEL, &p, &n)) {
        copy_name(name, sizeof(name), p, n);
      }
      const IfSnap* s =
          find_snap(snaps, nsnaps, static_cast<int>(ifa.ifa_index), name);
      if (s == nullptr) {
        return emit_err(pack, -kEnodev, hdr, pid);
      }
      uint32_t addr = 0;
      bool have = false;
      if (find_attr(msg, msg_len, start, DAVEOS_IFA_LOCAL, &p, &n) && n >= 4) {
        addr = load_be32(p);
        have = true;
      } else if (find_attr(msg, msg_len, start, DAVEOS_IFA_ADDRESS, &p, &n) &&
                 n >= 4) {
        addr = load_be32(p);
        have = true;
      }
      Ipv4::IfConfig cfg = s->cfg;
      if (hdr.nlmsg_type == DAVEOS_RTM_DELADDR) {
        if (have && cfg.addr != addr) {
          return emit_err(pack, -kEinval, hdr, pid);
        }
        cfg.addr = 0;
        cfg.netmask = 0;
        cfg.configured = false;
      } else {
        if (!have) {
          return emit_err(pack, -kEinval, hdr, pid);
        }
        cfg.addr = addr;
        cfg.netmask = mask_from_prefix(ifa.ifa_prefixlen);
        cfg.configured = addr != 0;
      }
      if (auto st = Ipv4::set_ifconfig(s->name, cfg, Ipv4::Update::Address); !st) {
        return emit_err(pack, -kEnodev, hdr, pid);
      }
      return finish_ok();
    }
    case DAVEOS_RTM_NEWROUTE:
    case DAVEOS_RTM_DELROUTE: {
      if (msg_len < sizeof(hdr) + sizeof(DaveRtMsg)) {
        return emit_err(pack, -kEinval, hdr, pid);
      }
      DaveRtMsg rtm{};
      std::memcpy(&rtm, msg + sizeof(hdr), sizeof(rtm));
      if (rtm.rtm_family != DAVEOS_AF_INET &&
          rtm.rtm_family != DAVEOS_AF_UNSPEC) {
        return emit_err(pack, -kEinval, hdr, pid);
      }
      if (rtm.rtm_dst_len != 0) {
        return emit_err(pack, -kEopnotsupp, hdr, pid);
      }
      uint32_t start = sizeof(hdr) + sizeof(rtm);
      const uint8_t* p = nullptr;
      uint16_t n = 0;
      int oif = 0;
      uint32_t gw = 0;
      bool have_gw = false;
      if (find_attr(msg, msg_len, start, DAVEOS_RTA_OIF, &p, &n) && n >= 4) {
        std::memcpy(&oif, p, sizeof(oif));
      }
      if (find_attr(msg, msg_len, start, DAVEOS_RTA_GATEWAY, &p, &n) && n >= 4) {
        gw = load_be32(p);
        have_gw = true;
      }
      const IfSnap* s = route_iface(snaps, nsnaps, oif);
      if (hdr.nlmsg_type == DAVEOS_RTM_DELROUTE && oif <= 0 && have_gw) {
        s = nullptr;
        for (int i = 0; i < nsnaps; i++) {
          if (snaps[i].cfg.gateway == gw) {
            s = &snaps[i];
            break;
          }
        }
      }
      if (s == nullptr) {
        return emit_err(pack, -kEnodev, hdr, pid);
      }
      Ipv4::IfConfig cfg = s->cfg;
      if (hdr.nlmsg_type == DAVEOS_RTM_DELROUTE) {
        cfg.gateway = 0;
      } else {
        if (!have_gw || gw == 0) {
          return emit_err(pack, -kEinval, hdr, pid);
        }
        cfg.gateway = gw;
      }
      if (auto st = Ipv4::set_ifconfig(s->name, cfg, Ipv4::Update::Gateway); !st) {
        return emit_err(pack, -kEnodev, hdr, pid);
      }
      return finish_ok();
    }
    default:
      return emit_err(pack, -kEopnotsupp, hdr, pid);
  }
}

}  // namespace

std::unique_ptr<NlSock> NlSock::create(int protocol) {
  ensure_table();
  if (protocol != DAVEOS_NETLINK_ROUTE) {
    return {};
  }
  return std::unique_ptr<NlSock>(new (std::nothrow) NlSock());
}

NlSock::~NlSock() {
  ensure_table();
  IrqSave lock;
  unregister_locked(this);
  if (wait_ != nullptr) {
    Thread* w = wait_;
    wait_ = nullptr;
    wait_proc_ = nullptr;
    set_result(w, -1);
    wake_one(w);
  }
  pollers_.wake_all();
}

KStatus NlSock::bind_port(uint32_t port, uint32_t groups) {
  ensure_table();
  IrqSave lock;
  if (bound_) {
    return kerr(KError::Inval);
  }
  if (port == 0) {
    port = alloc_port_locked();
    if (port == 0) {
      return kerr(KError::Nomem);
    }
  } else if (find_port_locked(port) != nullptr) {
    return kerr(KError::Exist);
  }
  if (!register_locked(port, this)) {
    return kerr(KError::Nomem);
  }
  port_ = port;
  groups_ = groups;
  bound_ = true;
  return kok();
}

KStatus NlSock::ensure_bound() {
  if (bound_) {
    return kok();
  }
  return bind_port(0, groups_);
}

KStatus NlSock::connect_port(uint32_t port, uint32_t groups) {
  if (auto st = ensure_bound(); !st) {
    return st;
  }
  connected_ = true;
  peer_port_ = port;
  peer_groups_ = groups;
  return kok();
}

KStatus NlSock::local(NlAddr* out) {
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  if (auto st = ensure_bound(); !st) {
    return st;
  }
  out->port = port_;
  out->groups = groups_;
  return kok();
}

KStatus NlSock::peer(NlAddr* out) {
  if (out == nullptr || !connected_) {
    return kerr(KError::Inval);
  }
  out->port = peer_port_;
  out->groups = peer_groups_;
  return kok();
}

bool NlSock::enqueue_locked(uint32_t src_port, std::unique_ptr<uint8_t[]> data,
                            uint32_t len) {
  if (!data || len == 0) {
    return false;
  }
  Dgram msg{};
  msg.src_port = src_port;
  msg.len = len;
  msg.data = std::move(data);
  memacct::heap_add(memacct::HeapUse::Net, len);
  if (!inbox_.try_emplace_back(std::move(msg))) {
    return false;
  }
  pollers_.wake_all();
  Thread* w = wait_;
  wait_ = nullptr;
  wait_proc_ = nullptr;
  if (w != nullptr) {
    set_result(w, 0);
    wake_one(w);
  }
  return true;
}

KStatus NlSock::deliver_kernel(const uint8_t* data, size_t len) {
  Pack pack;
  if (!pack.init()) {
    return kerr(KError::Nomem);
  }
  uint32_t off = 0;
  while (off + sizeof(DaveNlMsgHdr) <= len) {
    DaveNlMsgHdr hdr{};
    std::memcpy(&hdr, data + off, sizeof(hdr));
    if (hdr.nlmsg_len < sizeof(hdr) || off + hdr.nlmsg_len > len) {
      if (!emit_err(&pack, -kEinval, hdr, port_)) {
        return kerr(KError::Nomem);
      }
      break;
    }
    if (!handle_one(port_, data + off, hdr.nlmsg_len, &pack)) {
      return kerr(KError::Nomem);
    }
    uint32_t step = align4(hdr.nlmsg_len);
    if (step == 0) {
      break;
    }
    off += step;
  }
  if (off == 0) {
    return kerr(KError::Inval);
  }
  if (!pack.flush()) {
    return kerr(KError::Nomem);
  }
  IrqSave lock;
  for (int i = 0; i < pack.n; i++) {
    if (!enqueue_locked(0, std::move(pack.reps[i].data), pack.reps[i].len)) {
      return kerr(KError::Nomem);
    }
  }
  return kok();
}

KResult<int64_t> NlSock::send_kbuf(const uint8_t* data, size_t len,
                                   const NlAddr* dest) {
  if (len > DAVEOS_NL_REQ_MAX) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0) {
    return int64_t{0};
  }
  if (data == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (auto st = ensure_bound(); !st) {
    return kerr_t<int64_t>(st.error());
  }

  uint32_t dest_port = 0;
  bool kernel = true;
  if (dest != nullptr) {
    if (dest->port == 0 && dest->groups != 0) {
      return kerr_t<int64_t>(KError::Inval);
    }
    dest_port = dest->port;
    kernel = dest_port == 0;
  } else if (connected_) {
    dest_port = peer_port_;
    kernel = dest_port == 0;
  }
  if (kernel) {
    if (auto st = deliver_kernel(data, len); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return static_cast<int64_t>(len);
  }

  auto copy = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[len]);
  if (!copy) {
    return kerr_t<int64_t>(KError::Nomem);
  }
  std::memcpy(copy.get(), data, len);
  IrqSave lock;
  NlSock* peer = find_port_locked(dest_port);
  if (peer == nullptr) {
    return kerr_t<int64_t>(KError::NotFound);
  }
  if (!peer->enqueue_locked(port_, std::move(copy), static_cast<uint32_t>(len))) {
    return kerr_t<int64_t>(KError::Nomem);
  }
  return static_cast<int64_t>(len);
}

KResult<int64_t> NlSock::send_user(uintptr_t user_buf, size_t len,
                                   const NlAddr* dest) {
  if (len > DAVEOS_NL_REQ_MAX) {
    return kerr_t<int64_t>(KError::Inval);
  }
  uint8_t stack[DAVEOS_NL_REQ_MAX];
  if (len > 0 && !UAccess::copyin(stack, user_buf, len)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return send_kbuf(stack, len, dest);
}

KResult<int64_t> NlSock::pop(uint8_t* kbuf, uintptr_t user_buf, size_t len,
                             bool user, NlAddr* src) {
  for (;;) {
    Dgram msg{};
    bool have = false;
    {
      IrqSave lock;
      if (!inbox_.empty()) {
        msg = std::move(inbox_[0]);
        for (size_t i = 1; i < inbox_.size(); i++) {
          inbox_[i - 1] = std::move(inbox_[i]);
        }
        inbox_.pop_back();
        have = true;
      } else if (!user || wait_ != nullptr || io_nonblock_now() || scheduler.current == nullptr ||
                 Process::current == nullptr) {
        return kerr_t<int64_t>(KError::Again);
      } else {
        wait_ = scheduler.current;
        wait_proc_ = Process::current;
        thread_arm_io_cancel(*scheduler.current, &NlSock::cancel_wait_io, this);
        scheduler.current->state = THREAD_WAITING;
      }
    }
    if (!have) {
      int64_t wres = thread_wait_io();
      if (wres == -DAVEOS_EINTR) {
        return kerr_t<int64_t>(KError::Intr);
      }
      if (wres < 0) {
        return kerr_t<int64_t>(KError::Inval);
      }
      continue;
    }
    size_t n = msg.len < len ? msg.len : len;
    if (user) {
      if (n > 0 && !UAccess::copyout(user_buf, msg.data.get(), n)) {
        return kerr_t<int64_t>(KError::Fault);
      }
    } else if (kbuf != nullptr && n > 0) {
      std::memcpy(kbuf, msg.data.get(), n);
    }
    if (src != nullptr) {
      src->port = msg.src_port;
      src->groups = 0;
    }
    return static_cast<int64_t>(n);
  }
}

KResult<int64_t> NlSock::recv_kbuf(uint8_t* buf, size_t len, NlAddr* src) {
  return pop(buf, 0, len, false, src);
}

KResult<int64_t> NlSock::recv_user(uintptr_t user_buf, size_t len, NlAddr* src) {
  return pop(nullptr, user_buf, len, true, src);
}

KResult<int64_t> NlSock::read(uintptr_t user_buf, size_t len) {
  return recv_user(user_buf, len, nullptr);
}

bool NlSock::cancel_wait_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* self = static_cast<NlSock*>(ctx);
  IrqSave lock;
  if (self->wait_ != t) {
    return false;
  }
  self->wait_ = nullptr;
  self->wait_proc_ = nullptr;
  return true;
}

KResult<int64_t> NlSock::write(uintptr_t user_buf, size_t len) {
  return send_user(user_buf, len, nullptr);
}

uint16_t NlSock::poll(uint16_t events) const {
  uint16_t re = 0;
  IrqSave lock;
  if ((events & DAVEOS_POLLIN) != 0 && !inbox_.empty()) {
    re |= DAVEOS_POLLIN;
  }
  if ((events & DAVEOS_POLLOUT) != 0) {
    re |= DAVEOS_POLLOUT;
  }
  return re;
}

void NlSock::poll_subscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.add(&w);
}

void NlSock::poll_unsubscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.remove(&w);
}

uint32_t NlSock::mode() const { return VFS_S_IFSOCK | 0600; }

void netlink_self_check() {
  auto fail = [](const char* msg) {
    printf("netlink FAIL: %s\n", msg);
    for (;;) {
    }
  };

  static_assert(sizeof(DaveNlMsgHdr) == 16);
  static_assert(sizeof(DaveNlAttr) == 4);
  static_assert(sizeof(DaveIfInfoMsg) == 16);
  static_assert(sizeof(DaveIfAddrMsg) == 8);
  static_assert(sizeof(DaveRtMsg) == 12);
  static_assert(sizeof(DaveSockaddrNl) == 12);

  auto sock = NlSock::create(DAVEOS_NETLINK_ROUTE);
  if (!sock || !sock->bind_port(0, 0)) {
    fail("socket");
  }
  uint8_t buf[kDgram];

  auto recv_kernel = [&]() -> uint32_t {
    NlAddr src{};
    auto n = sock->recv_kbuf(buf, sizeof(buf), &src);
    if (!n || *n <= 0) {
      fail("recv");
    }
    if (src.port != 0) {
      fail("kernel port");
    }
    return static_cast<uint32_t>(*n);
  };

  auto send_req = [&](MsgBuf& b) {
    auto n = sock->send_kbuf(b.data, b.len, nullptr);
    if (!n || static_cast<uint32_t>(*n) != b.len) {
      fail("send");
    }
  };

  int lo_index = 0;
  {
    MsgBuf b;
    b.begin(DAVEOS_RTM_GETLINK, DAVEOS_NLM_F_REQUEST | DAVEOS_NLM_F_DUMP, 1,
            sock->port());
    DaveIfInfoMsg ifi{};
    b.put_raw(&ifi, sizeof(ifi));
    send_req(b);
    bool done = false;
    bool saw = false;
    for (int i = 0; i < 8 && !done; i++) {
      uint32_t n = recv_kernel();
      uint32_t off = 0;
      while (off + sizeof(DaveNlMsgHdr) <= n) {
        DaveNlMsgHdr h{};
        std::memcpy(&h, buf + off, sizeof(h));
        if (h.nlmsg_len < sizeof(h) || off + h.nlmsg_len > n) {
          fail("link trunc");
        }
        if (h.nlmsg_type == DAVEOS_NLMSG_ERROR) {
          fail("link error");
        }
        if (h.nlmsg_type == DAVEOS_NLMSG_DONE) {
          done = true;
        } else if (h.nlmsg_type == DAVEOS_RTM_NEWLINK &&
                   h.nlmsg_len >= sizeof(h) + sizeof(DaveIfInfoMsg)) {
          DaveIfInfoMsg info{};
          std::memcpy(&info, buf + off + sizeof(h), sizeof(info));
          const uint8_t* p = nullptr;
          uint16_t an = 0;
          if (find_attr(buf + off, h.nlmsg_len, sizeof(h) + sizeof(info),
                        DAVEOS_IFLA_IFNAME, &p, &an)) {
            char name[16];
            copy_name(name, sizeof(name), p, an);
            if (std::strcmp(name, "lo") == 0) {
              if ((info.ifi_flags & DAVEOS_IFF_LOOPBACK) == 0 ||
                  (info.ifi_flags & DAVEOS_IFF_UP) == 0 || info.ifi_index <= 0) {
                fail("lo flags");
              }
              lo_index = info.ifi_index;
              saw = true;
            }
          }
        }
        off += align4(h.nlmsg_len);
      }
    }
    if (!done || !saw) {
      fail("lo link");
    }
  }

  {
    MsgBuf b;
    b.begin(DAVEOS_RTM_GETADDR, DAVEOS_NLM_F_REQUEST | DAVEOS_NLM_F_DUMP, 2,
            sock->port());
    uint8_t family = static_cast<uint8_t>(DAVEOS_AF_INET);
    b.put_raw(&family, 1);
    send_req(b);
    bool done = false;
    bool saw = false;
    for (int i = 0; i < 8 && !done; i++) {
      uint32_t n = recv_kernel();
      uint32_t off = 0;
      while (off + sizeof(DaveNlMsgHdr) <= n) {
        DaveNlMsgHdr h{};
        std::memcpy(&h, buf + off, sizeof(h));
        if (h.nlmsg_len < sizeof(h) || off + h.nlmsg_len > n) {
          fail("addr trunc");
        }
        if (h.nlmsg_type == DAVEOS_NLMSG_ERROR) {
          fail("addr error");
        }
        if (h.nlmsg_type == DAVEOS_NLMSG_DONE) {
          done = true;
        } else if (h.nlmsg_type == DAVEOS_RTM_NEWADDR &&
                   h.nlmsg_len >= sizeof(h) + sizeof(DaveIfAddrMsg)) {
          DaveIfAddrMsg ifa{};
          std::memcpy(&ifa, buf + off + sizeof(h), sizeof(ifa));
          const uint8_t* p = nullptr;
          uint16_t an = 0;
          if (ifa.ifa_index == static_cast<uint32_t>(lo_index) &&
              ifa.ifa_prefixlen == 8 &&
              find_attr(buf + off, h.nlmsg_len, sizeof(h) + sizeof(ifa),
                        DAVEOS_IFA_ADDRESS, &p, &an) &&
              an >= 4 && load_be32(p) == 0x7f000001u) {
            saw = true;
          }
        }
        off += align4(h.nlmsg_len);
      }
    }
    if (!done || !saw) {
      fail("lo addr");
    }
  }

  {
    MsgBuf b;
    b.begin(DAVEOS_RTM_GETROUTE, DAVEOS_NLM_F_REQUEST | DAVEOS_NLM_F_DUMP, 3,
            sock->port());
    DaveRtMsg rtm{};
    rtm.rtm_family = static_cast<uint8_t>(DAVEOS_AF_INET);
    b.put_raw(&rtm, sizeof(rtm));
    send_req(b);
    bool done = false;
    bool local = false;
    bool link = false;
    for (int i = 0; i < 8 && !done; i++) {
      uint32_t n = recv_kernel();
      uint32_t off = 0;
      while (off + sizeof(DaveNlMsgHdr) <= n) {
        DaveNlMsgHdr h{};
        std::memcpy(&h, buf + off, sizeof(h));
        if (h.nlmsg_len < sizeof(h) || off + h.nlmsg_len > n) {
          fail("route trunc");
        }
        if (h.nlmsg_type == DAVEOS_NLMSG_ERROR) {
          fail("route error");
        }
        if (h.nlmsg_type == DAVEOS_NLMSG_DONE) {
          done = true;
        } else if (h.nlmsg_type == DAVEOS_RTM_NEWROUTE &&
                   h.nlmsg_len >= sizeof(h) + sizeof(DaveRtMsg)) {
          DaveRtMsg rt{};
          std::memcpy(&rt, buf + off + sizeof(h), sizeof(rt));
          const uint8_t* p = nullptr;
          uint16_t an = 0;
          uint32_t oif = 0;
          if (find_attr(buf + off, h.nlmsg_len, sizeof(h) + sizeof(rt),
                        DAVEOS_RTA_OIF, &p, &an) &&
              an >= 4) {
            std::memcpy(&oif, p, sizeof(oif));
          }
          if (oif == static_cast<uint32_t>(lo_index) &&
              find_attr(buf + off, h.nlmsg_len, sizeof(h) + sizeof(rt),
                        DAVEOS_RTA_DST, &p, &an) &&
              an >= 4) {
            uint32_t dst = load_be32(p);
            if (rt.rtm_dst_len == 32 && rt.rtm_type == DAVEOS_RTN_LOCAL &&
                dst == 0x7f000001u) {
              local = true;
            }
            if (rt.rtm_dst_len == 8 && rt.rtm_type == DAVEOS_RTN_UNICAST &&
                dst == 0x7f000000u) {
              link = true;
            }
          }
        }
        off += align4(h.nlmsg_len);
      }
    }
    if (!done || !local || !link) {
      fail("lo route");
    }
  }

  Ipv4::IfConfig saved{};
  if (!Ipv4::get_ifconfig("lo", &saved)) {
    fail("lo cfg");
  }
  auto restore = [&]() { (void)Ipv4::set_ifconfig("lo", saved); };
  uint32_t want = 0x0a000202u;
  if (saved.gateway == want) {
    want = 0x0a000203u;
  }
  {
    MsgBuf b;
    b.begin(DAVEOS_RTM_NEWROUTE,
            DAVEOS_NLM_F_REQUEST | DAVEOS_NLM_F_ACK, 4, sock->port());
    DaveRtMsg rtm{};
    rtm.rtm_family = static_cast<uint8_t>(DAVEOS_AF_INET);
    rtm.rtm_table = DAVEOS_RT_TABLE_MAIN;
    rtm.rtm_protocol = DAVEOS_RTPROT_STATIC;
    rtm.rtm_scope = DAVEOS_RT_SCOPE_UNIVERSE;
    rtm.rtm_type = DAVEOS_RTN_UNICAST;
    b.put_raw(&rtm, sizeof(rtm));
    b.put_be(DAVEOS_RTA_GATEWAY, want);
    b.put_u32(DAVEOS_RTA_OIF, static_cast<uint32_t>(lo_index));
    send_req(b);
    uint32_t n = recv_kernel();
    if (n < sizeof(DaveNlMsgHdr) + 4) {
      restore();
      fail("set ack");
    }
    DaveNlMsgHdr h{};
    std::memcpy(&h, buf, sizeof(h));
    int32_t err = 0;
    std::memcpy(&err, buf + sizeof(h), sizeof(err));
    Ipv4::IfConfig now{};
    if (h.nlmsg_type != DAVEOS_NLMSG_ERROR || err != 0 ||
        !Ipv4::get_ifconfig("lo", &now) || now.gateway != want ||
        now.addr != saved.addr) {
      restore();
      fail("gateway set");
    }
  }
  {
    MsgBuf b;
    b.begin(DAVEOS_RTM_DELROUTE,
            DAVEOS_NLM_F_REQUEST | DAVEOS_NLM_F_ACK, 5, sock->port());
    DaveRtMsg rtm{};
    rtm.rtm_family = static_cast<uint8_t>(DAVEOS_AF_INET);
    rtm.rtm_table = DAVEOS_RT_TABLE_MAIN;
    rtm.rtm_scope = DAVEOS_RT_SCOPE_UNIVERSE;
    rtm.rtm_type = DAVEOS_RTN_UNICAST;
    b.put_raw(&rtm, sizeof(rtm));
    b.put_u32(DAVEOS_RTA_OIF, static_cast<uint32_t>(lo_index));
    send_req(b);
    uint32_t n = recv_kernel();
    DaveNlMsgHdr h{};
    int32_t err = -1;
    if (n >= sizeof(h) + 4) {
      std::memcpy(&h, buf, sizeof(h));
      std::memcpy(&err, buf + sizeof(h), sizeof(err));
    }
    Ipv4::IfConfig now{};
    bool ok = h.nlmsg_type == DAVEOS_NLMSG_ERROR && err == 0 &&
              Ipv4::get_ifconfig("lo", &now) && now.gateway == 0;
    restore();
    if (!ok) {
      fail("gateway clear");
    }
  }

  auto a = NlSock::create(DAVEOS_NETLINK_ROUTE);
  auto b = NlSock::create(DAVEOS_NETLINK_ROUTE);
  if (!a || !b || !a->bind_port(0, 0) || !b->bind_port(0, 0)) {
    fail("pair");
  }
  uint8_t ping[4] = {1, 2, 3, 4};
  NlAddr to{};
  to.port = b->port();
  auto sn = a->send_kbuf(ping, sizeof(ping), &to);
  uint8_t got[4]{};
  NlAddr src{};
  auto rn = b->recv_kbuf(got, sizeof(got), &src);
  if (!sn || *sn != 4 || !rn || *rn != 4 || src.port != a->port() ||
      std::memcmp(got, ping, 4) != 0) {
    fail("unicast");
  }
  printf("netlink ok\n");
}
