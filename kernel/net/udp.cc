#include "udp.h"

#include "daveos_syscalls.h"
#include "ipv4.h"
#include "ipv6.h"
#include "irqsave.h"
#include "poll.h"
#include "ns.h"
#include "process.h"
#include "sched.h"
#include "thread.h"
#include "uaccess.h"
#include "vfs.h"

#include <cstdio>
#include <cstring>
#include <new>

namespace {

constexpr uint16_t kEphemeralBase = 49152;
constexpr uint16_t kEphemeralEnd = 65535;
constexpr size_t kUdpHdr = 8;
constexpr uint8_t kIpProtoUdp = 17;

constexpr size_t kPortSlots = 1024;

struct PortSlot {
  uint16_t port = 0;
  UdpSock* sock = nullptr;
};

PortSlot g_ports[kPortSlots]{};
uint16_t g_ephemeral = kEphemeralBase;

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

void put_be16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v >> 8);
  p[1] = static_cast<uint8_t>(v);
}

uint16_t be16(uint8_t const* p) {
  return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

uint32_t udp4_csum_add(uint32_t sum, uint8_t const* data, size_t len) {
  for (size_t i = 0; i + 1 < len; i += 2) {
    sum += (static_cast<uint16_t>(data[i]) << 8) | data[i + 1];
  }
  if ((len & 1u) != 0) {
    sum += static_cast<uint16_t>(data[len - 1]) << 8;
  }
  return sum;
}

uint16_t udp4_csum_fold(uint32_t sum) {
  while ((sum >> 16) != 0) {
    sum = (sum & 0xffffu) + (sum >> 16);
  }
  return static_cast<uint16_t>(~sum);
}

uint16_t udp4_checksum(uint32_t src, uint32_t dst, std::span<const uint8_t> udp) {
  uint32_t sum = 0;
  sum += (src >> 16) & 0xffffu;
  sum += src & 0xffffu;
  sum += (dst >> 16) & 0xffffu;
  sum += dst & 0xffffu;
  sum += kIpProtoUdp;
  sum += static_cast<uint16_t>(udp.size());
  sum = udp4_csum_add(sum, udp.data(), udp.size());
  uint16_t folded = udp4_csum_fold(sum);
  return folded == 0 ? 0xffffu : folded;
}

bool udp4_checksum_ok(uint32_t src, uint32_t dst, std::span<const uint8_t> udp) {
  uint16_t const got = be16(udp.data() + 6);
  if (got == 0) {
    return true; /* IPv4 UDP checksum is optional. */
  }
  uint32_t sum = 0;
  sum += (src >> 16) & 0xffffu;
  sum += src & 0xffffu;
  sum += (dst >> 16) & 0xffffu;
  sum += dst & 0xffffu;
  sum += kIpProtoUdp;
  sum += static_cast<uint16_t>(udp.size());
  sum = udp4_csum_add(sum, udp.data(), udp.size());
  return udp4_csum_fold(sum) == 0;
}

bool udp_in_rx_ns(const UdpSock* sock) {
  NetNamespace* rx = Ns::rx_net();
  return sock != nullptr &&
         (sock->net_ns() == nullptr || rx == nullptr || sock->net_ns() == rx);
}

UdpSock* find_sock(uint32_t dst_ip, uint16_t dst_port, NetDevice* dev) {
  UdpSock* wild = nullptr;
  for (PortSlot const& s : g_ports) {
    if (s.sock == nullptr || s.port != dst_port || !udp_in_rx_ns(s.sock)) {
      continue;
    }
    if (!s.sock->matches(dst_ip, dst_port) || !s.sock->accepts_if(dev)) {
      continue;
    }
    /* Prefer a socket bound to the exact address over INADDR_ANY. */
    if (s.sock->bound_addr() != 0) {
      return s.sock;
    }
    if (wild == nullptr) {
      wild = s.sock;
    }
  }
  return wild;
}

KStatus register_port(uint16_t port, UdpSock* sock) {
  for (PortSlot const& s : g_ports) {
    if (s.sock != nullptr && s.port == port &&
        s.sock->local_addr().family == sock->local_addr().family &&
        s.sock->net_ns() == sock->net_ns()) {
      return kerr(KError::Exist);
    }
  }
  for (PortSlot& s : g_ports) {
    if (s.sock == nullptr) {
      s.port = port;
      s.sock = sock;
      return kok();
    }
  }
  return kerr(KError::Nomem);
}

void unregister_sock(UdpSock* sock) {
  for (PortSlot& s : g_ports) {
    if (s.sock == sock) {
      s.sock = nullptr;
      s.port = 0;
    }
  }
}

}  // namespace

namespace Udp {

void input(uint32_t src_ip, uint32_t dst_ip, std::span<const uint8_t> udp,
           NetDevice* dev) {
  if (udp.size() < kUdpHdr) {
    return;
  }
  uint16_t src_port = be16(udp.data());
  uint16_t dst_port = be16(udp.data() + 2);
  uint16_t len = be16(udp.data() + 4);
  if (len < kUdpHdr || len > udp.size()) {
    return;
  }
  if (!udp4_checksum_ok(src_ip, dst_ip, udp.first(len))) {
    return;
  }
  auto payload = udp.subspan(kUdpHdr, len - kUdpHdr);

  IrqSave lock;
  UdpSock* sock = find_sock(dst_ip, dst_port, dev);
  if (sock != nullptr) {
    (void)sock->enqueue_rx(src_ip, src_port, payload);
    return;
  }
  /* An AF_INET6 socket bound to :: (or to this mapped address) receives
   * the datagram with an IPv4-mapped source. A socket bound to a real
   * IPv6 address does not match. */
  uint8_t dst6[16];
  uint8_t src6[16];
  ip6_set_v4mapped(dst6, dst_ip);
  ip6_set_v4mapped(src6, src_ip);
  UdpSock* wild = nullptr;
  UdpSock* v6 = nullptr;
  for (PortSlot const& s : g_ports) {
    if (s.sock == nullptr || !udp_in_rx_ns(s.sock) ||
        !s.sock->matches6(dst6, dst_port) || !s.sock->accepts_if(dev)) {
      continue;
    }
    if (!ip6_is_unspec(s.sock->local_addr().addr6)) {
      v6 = s.sock;
      break;
    }
    if (wild == nullptr) {
      wild = s.sock;
    }
  }
  if (v6 == nullptr) {
    v6 = wild;
  }
  if (v6 != nullptr) {
    (void)v6->enqueue_rx6(src6, src_port, payload);
  }
}

void input6(uint8_t const src_ip[16], uint8_t const dst_ip[16],
            std::span<const uint8_t> udp, NetDevice* dev) {
  if (udp.size() < kUdpHdr) {
    return;
  }
  uint16_t src_port = be16(udp.data());
  uint16_t dst_port = be16(udp.data() + 2);
  uint16_t len = be16(udp.data() + 4);
  if (len < kUdpHdr || len > udp.size()) {
    return;
  }
  if (be16(udp.data() + 6) == 0) {
    return;
  }
  if (Ipv6::upper_checksum(src_ip, dst_ip, kIpProtoUdp, udp.first(len)) != 0) {
    return;
  }
  auto payload = udp.subspan(kUdpHdr, len - kUdpHdr);

  IrqSave lock;
  UdpSock* wild = nullptr;
  UdpSock* sock = nullptr;
  for (PortSlot const& s : g_ports) {
    if (s.sock == nullptr || !udp_in_rx_ns(s.sock) ||
        !s.sock->matches6(dst_ip, dst_port) || !s.sock->accepts_if(dev)) {
      continue;
    }
    if (!ip6_is_unspec(s.sock->local_addr().addr6)) {
      sock = s.sock;
      break;
    }
    if (wild == nullptr) {
      wild = s.sock;
    }
  }
  if (sock == nullptr) {
    sock = wild;
  }
  if (sock == nullptr) {
    return;
  }
  (void)sock->enqueue_rx6(src_ip, src_port, payload);
}

}  // namespace Udp

std::unique_ptr<UdpSock> UdpSock::create() {
  auto sock = std::unique_ptr<UdpSock>(new (std::nothrow) UdpSock());
  if (sock) {
    /* IRQ enqueue must not reallocate the vector. */
    sock->inbox_.reserve(512);
    sock->net_ns_ = KRefPtr<NetNamespace>::share(Ns::current_net());
  }
  return sock;
}

UdpSock::~UdpSock() {
  IrqSave lock;
  unregister_sock(this);
  if (wait_ != nullptr) {
    Thread* w = wait_;
    wait_ = nullptr;
    wait_proc_ = nullptr;
    set_result(w, -1);
    wake_one(w);
  }
  pollers_.wake_all();
}

bool UdpSock::matches(uint32_t dst_ip, uint16_t dst_port) const {
  if (local_.family != DAVEOS_AF_INET || !bound_ || local_.port != dst_port) {
    return false;
  }
  return local_.addr == 0 || local_.addr == dst_ip;
}

bool UdpSock::matches6(uint8_t const dst[16], uint16_t dst_port) const {
  if (local_.family != DAVEOS_AF_INET6 || !bound_ || local_.port != dst_port) {
    return false;
  }
  return ip6_is_unspec(local_.addr6) || ip6_eq(local_.addr6, dst);
}

bool UdpSock::accepts_if(NetDevice const* dev) const {
  if (bound_ifname_[0] == '\0') {
    return true;
  }
  return dev != nullptr && dev->name() != nullptr &&
         std::strcmp(bound_ifname_, dev->name()) == 0;
}

void UdpSock::set_bound_if(char const* name) {
  std::memset(bound_ifname_, 0, sizeof(bound_ifname_));
  if (name == nullptr || name[0] == '\0') {
    return;
  }
  std::snprintf(bound_ifname_, sizeof(bound_ifname_), "%s", name);
}

uint16_t UdpSock::alloc_ephemeral() {
  for (uint16_t n = 0; n < (kEphemeralEnd - kEphemeralBase + 1); n++) {
    uint16_t candidate = g_ephemeral;
    if (g_ephemeral == kEphemeralEnd) {
      g_ephemeral = kEphemeralBase;
    } else {
      g_ephemeral = static_cast<uint16_t>(g_ephemeral + 1);
    }
    bool used = false;
    for (PortSlot const& s : g_ports) {
      if (s.sock != nullptr && s.port == candidate) {
        used = true;
        break;
      }
    }
    if (!used) {
      return candidate;
    }
  }
  return 0;
}

KStatus UdpSock::ensure_bound() {
  if (bound_) {
    return kok();
  }
  InetAddr any{};
  any.family = local_.family;
  return bind(any);
}

KStatus UdpSock::bind(const InetAddr& addr) {
  if (!inet_is_any(addr) && !Ns::can_route(net_ns(), addr)) {
    return kerr(KError::Acces);
  }
  IrqSave lock;
  if (bound_) {
    return kerr(KError::Inval);
  }
  uint16_t port = addr.port;
  if (port == 0) {
    port = alloc_ephemeral();
    if (port == 0) {
      return kerr(KError::Nomem);
    }
  }
  if (addr.family != local_.family) {
    return kerr(KError::Inval);
  }
  if (auto st = register_port(port, this); !st) {
    return st;
  }
  local_.addr = addr.addr;
  ip6_copy(local_.addr6, addr.addr6);
  local_.port = port;
  bound_ = true;
  return kok();
}

KStatus UdpSock::connect(const InetAddr& addr) {
  if (!Ns::can_route(net_ns(), addr)) return kerr(KError::Acces);
  if (addr.port == 0 || addr.family != local_.family) {
    return kerr(KError::Inval);
  }
  if (auto st = ensure_bound(); !st) {
    return st;
  }
  IrqSave lock;
  peer_ = addr;
  connected_ = true;
  return kok();
}

bool UdpSock::enqueue_rx(uint32_t src_ip, uint16_t src_port,
                         std::span<const uint8_t> payload) {
  /* Caller holds IrqSave (or runs under IRQ disable). */
  if (payload.size() > DAVEOS_UDP_DGRAM_MAX) {
    return false;
  }
  if (inbox_bytes_ + payload.size() > DAVEOS_UDP_DGRAM_BUDGET ||
      inbox_.size() >= inbox_.capacity()) {
    return false;
  }
  if (connected_ &&
      (peer_.addr != src_ip || peer_.port != src_port)) {
    return false;
  }
  Dgram msg{};
  msg.src_ip = src_ip;
  msg.src_port = src_port;
  msg.len = payload.size();
  if (msg.len > 0) {
    msg.data.reset(new (std::nothrow) uint8_t[msg.len]);
    if (!msg.data) {
      return false;
    }
    std::memcpy(msg.data.get(), payload.data(), msg.len);
  }
  msg.family = DAVEOS_AF_INET;
  size_t const before = inbox_.size();
  inbox_.push_back(std::move(msg));
  if (inbox_.size() != before + 1) {
    return false;
  }
  inbox_bytes_ += payload.size();
  Thread* w = wait_;
  wait_ = nullptr;
  wait_proc_ = nullptr;
  pollers_.wake_all();
  if (w != nullptr) {
    set_result(w, 0);
    wake_one(w);
  }
  return true;
}

bool UdpSock::enqueue_rx6(uint8_t const src[16], uint16_t src_port,
                          std::span<const uint8_t> payload) {
  if (payload.size() > DAVEOS_UDP6_DGRAM_MAX) {
    return false;
  }
  if (inbox_bytes_ + payload.size() > DAVEOS_UDP_DGRAM_BUDGET ||
      inbox_.size() >= inbox_.capacity()) {
    return false;
  }
  if (connected_ &&
      (peer_.family != DAVEOS_AF_INET6 || !ip6_eq(peer_.addr6, src) ||
       peer_.port != src_port)) {
    return false;
  }
  Dgram msg{};
  msg.family = DAVEOS_AF_INET6;
  ip6_copy(msg.src6, src);
  msg.src_port = src_port;
  msg.len = payload.size();
  if (msg.len > 0) {
    msg.data.reset(new (std::nothrow) uint8_t[msg.len]);
    if (!msg.data) {
      return false;
    }
    std::memcpy(msg.data.get(), payload.data(), msg.len);
  }
  size_t const before = inbox_.size();
  inbox_.push_back(std::move(msg));
  if (inbox_.size() != before + 1) {
    return false;
  }
  inbox_bytes_ += payload.size();
  Thread* w = wait_;
  wait_ = nullptr;
  wait_proc_ = nullptr;
  pollers_.wake_all();
  if (w != nullptr) {
    set_result(w, 0);
    wake_one(w);
  }
  return true;
}

KResult<int64_t> UdpSock::sendto_kbuf(const uint8_t* data, size_t len,
                                      const InetAddr* dest) {
  size_t const cap = local_.family == DAVEOS_AF_INET6 ? DAVEOS_UDP6_DGRAM_MAX
                                                      : DAVEOS_UDP_DGRAM_MAX;
  if (len > cap) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (auto st = ensure_bound(); !st) {
    return kerr_t<int64_t>(st.error());
  }

  InetAddr to{};
  if (dest != nullptr) {
    to = *dest;
  } else if (connected_) {
    to = peer_;
  } else {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (to.port == 0 || to.family != local_.family) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (!Ns::can_route(net_ns(), to) || net_ns() != Ns::current_net() ||
      (net_ns() != Ns::init_net() && bound_ifname_[0] != '\0' &&
       std::strcmp(bound_ifname_, "lo") != 0)) {
    return kerr_t<int64_t>(KError::Acces);
  }

  /* ::ffff:a.b.c.d leaves as IPv4. A socket bound to a real IPv6 address
   * cannot be the source. The datagram still has to fit one IPv4 frame. */
  bool const mapped =
      local_.family == DAVEOS_AF_INET6 && ip6_is_v4mapped(to.addr6);
  if (local_.family == DAVEOS_AF_INET6 && !mapped) {
    if (len > DAVEOS_UDP6_DGRAM_MAX) {
      return kerr_t<int64_t>(KError::Inval);
    }
    uint8_t src[16]{};
    if (ip6_is_unspec(local_.addr6)) {
      if (!Ipv6::choose_source(to.addr6, src)) {
        return kerr_t<int64_t>(KError::Inval);
      }
    } else {
      ip6_copy(src, local_.addr6);
    }
    size_t const pkt_len = kUdpHdr + len;
    uint8_t stack_pkt[kUdpHdr + 2048];
    std::unique_ptr<uint8_t[]> heap_pkt;
    uint8_t* packet = stack_pkt;
    if (pkt_len > sizeof(stack_pkt)) {
      heap_pkt.reset(new (std::nothrow) uint8_t[pkt_len]);
      if (!heap_pkt) {
        return kerr_t<int64_t>(KError::Nomem);
      }
      packet = heap_pkt.get();
    }
    put_be16(packet + 0, local_.port);
    put_be16(packet + 2, to.port);
    put_be16(packet + 4, static_cast<uint16_t>(kUdpHdr + len));
    put_be16(packet + 6, 0);
    if (len > 0) {
      std::memcpy(packet + kUdpHdr, data, len);
    }
    uint16_t sum =
        Ipv6::upper_checksum(src, to.addr6, kIpProtoUdp, {packet, pkt_len});
    if (sum == 0) {
      sum = 0xffff;
    }
    put_be16(packet + 6, sum);
    if (auto st = Ipv6::send(src, to.addr6, kIpProtoUdp, {packet, pkt_len});
        !st) {
      return kerr_t<int64_t>(st.error());
    }
    return static_cast<int64_t>(len);
  }

  if (mapped && len > DAVEOS_UDP_DGRAM_MAX) {
    return kerr_t<int64_t>(KError::Inval);
  }
  uint32_t src_ip = local_.addr;
  uint32_t dst_ip = to.addr;
  if (mapped) {
    if (!ip6_is_unspec(local_.addr6) && !ip6_is_v4mapped(local_.addr6)) {
      return kerr_t<int64_t>(KError::Inval);
    }
    src_ip = ip6_is_v4mapped(local_.addr6) ? ip6_mapped_v4(local_.addr6) : 0;
    dst_ip = ip6_mapped_v4(to.addr6);
  }
  size_t const pkt_len4 = kUdpHdr + len;
  uint8_t stack4[kUdpHdr + 2048];
  std::unique_ptr<uint8_t[]> heap4;
  uint8_t* packet = stack4;
  if (pkt_len4 > sizeof(stack4)) {
    heap4.reset(new (std::nothrow) uint8_t[pkt_len4]);
    if (!heap4) {
      return kerr_t<int64_t>(KError::Nomem);
    }
    packet = heap4.get();
  }
  put_be16(packet + 0, local_.port);
  put_be16(packet + 2, to.port);
  put_be16(packet + 4, static_cast<uint16_t>(kUdpHdr + len));
  put_be16(packet + 6, 0);
  if (len > 0) {
    std::memcpy(packet + kUdpHdr, data, len);
  }
  uint32_t csum_src = src_ip;
  if (csum_src == 0) {
    /* DHCP and other unbound sockets send from 0.0.0.0 until the iface
     * has an address. Use that same source in the checksum. */
    if (bound_ifname_[0] != '\0') {
      Ipv4::IfConfig cfg{};
      if (Ipv4::get_ifconfig(bound_ifname_, &cfg) && cfg.configured &&
          cfg.addr != 0) {
        csum_src = cfg.addr;
      }
    } else {
      (void)Ipv4::choose_source(dst_ip, &csum_src);
    }
  }
  put_be16(packet + 6, udp4_checksum(csum_src, dst_ip, {packet, pkt_len4}));

  char const* oif = bound_ifname_[0] != '\0' ? bound_ifname_ : nullptr;
  if (auto st = Ipv4::send(csum_src, dst_ip, kIpProtoUdp, {packet, pkt_len4},
                           1000, oif);
      !st) {
    return kerr_t<int64_t>(st.error());
  }
  return static_cast<int64_t>(len);
}

KResult<int64_t> UdpSock::sendto(uintptr_t user_buf, size_t len,
                                 const InetAddr* dest) {
  size_t const cap = local_.family == DAVEOS_AF_INET6 ? DAVEOS_UDP6_DGRAM_MAX
                                                      : DAVEOS_UDP_DGRAM_MAX;
  if (len > cap) {
    return kerr_t<int64_t>(KError::Inval);
  }
  uint8_t stack[2048];
  std::unique_ptr<uint8_t[]> heap;
  uint8_t* buf = stack;
  if (len > sizeof(stack)) {
    heap.reset(new (std::nothrow) uint8_t[len]);
    if (!heap) {
      return kerr_t<int64_t>(KError::Nomem);
    }
    buf = heap.get();
  }
  if (len > 0 && !UAccess::copyin(buf, user_buf, len)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return sendto_kbuf(buf, len, dest);
}

KResult<int64_t> UdpSock::recvfrom(uintptr_t user_buf, size_t len,
                                   InetAddr* src_out) {
  for (;;) {
    Dgram msg{};
    bool have = false;
    {
      IrqSave lock;
      if (!inbox_.empty()) {
        msg = std::move(inbox_[0]);
        if (inbox_bytes_ >= msg.len) {
          inbox_bytes_ -= msg.len;
        } else {
          inbox_bytes_ = 0;
        }
        for (size_t i = 1; i < inbox_.size(); i++) {
          inbox_[i - 1] = std::move(inbox_[i]);
        }
        inbox_.pop_back();
        have = true;
      } else if (wait_ != nullptr || io_nonblock_now() || scheduler.current == nullptr ||
                 Process::current == nullptr) {
        return kerr_t<int64_t>(KError::Again);
      } else {
        wait_ = scheduler.current;
        wait_proc_ = Process::current;
        thread_arm_io_cancel(*scheduler.current, &UdpSock::cancel_wait_io, this);
        scheduler.current->state = THREAD_WAITING;
        thread_apply_sock_timeout();
      }
    }
    if (!have) {
      int64_t wres = thread_wait_io();
      if (wres == -DAVEOS_EINTR) {
        return kerr_t<int64_t>(KError::Intr);
      }
      if (wres == -DAVEOS_EAGAIN) {
        return kerr_t<int64_t>(KError::Again);
      }
      if (wres < 0) {
        return kerr_t<int64_t>(KError::Inval);
      }
      continue;
    }
    size_t n = msg.len < len ? msg.len : len;
    if (n > 0 && !UAccess::copyout(user_buf, msg.data.get(), n)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    if (src_out != nullptr) {
      src_out->family = msg.family;
      src_out->addr = msg.src_ip;
      ip6_copy(src_out->addr6, msg.src6);
      src_out->port = msg.src_port;
    }
    return static_cast<int64_t>(n);
  }
}

KResult<int64_t> UdpSock::read(uintptr_t user_buf, size_t len) {
  return recvfrom(user_buf, len, nullptr);
}

bool UdpSock::cancel_wait_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* self = static_cast<UdpSock*>(ctx);
  IrqSave lock;
  if (self->wait_ != t) {
    return false;
  }
  self->wait_ = nullptr;
  self->wait_proc_ = nullptr;
  return true;
}

KResult<int64_t> UdpSock::write(uintptr_t user_buf, size_t len) {
  return sendto(user_buf, len, nullptr);
}

uint16_t UdpSock::poll(uint16_t events) const {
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

void UdpSock::poll_subscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.add(&w);
}

void UdpSock::poll_unsubscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.remove(&w);
}

uint32_t UdpSock::mode() const { return VFS_S_IFSOCK | 0600; }

int Udp::snapshot(DaveOsSockInfo* out, int max) {
  if (out == nullptr || max < 0) {
    return 0;
  }
  IrqSave lock;
  int n = 0;
  for (PortSlot const& s : g_ports) {
    if (s.sock == nullptr || n >= max) {
      continue;
    }
    DaveOsSockInfo& row = out[n++];
    row = {};
    row.proto = DAVEOS_NETSTAT_UDP;
    row.state = s.sock->connected() ? 1u : 0u;
    row.local_addr = s.sock->local_addr().addr;
    row.local_port = s.sock->local_addr().port;
    if (s.sock->connected()) {
      row.remote_addr = s.sock->peer_addr().addr;
      row.remote_port = s.sock->peer_addr().port;
    }
  }
  return n;
}
