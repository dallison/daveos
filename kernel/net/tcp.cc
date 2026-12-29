#include "tcp.h"

#include "daveos_syscalls.h"
#include "file.h"
#include "ipv4.h"
#include "ipv6.h"
#include "irqsave.h"
#include "memacct.h"
#include "poll.h"
#include "ns.h"
#include "process.h"
#include "sched.h"
#include "thread.h"
#include "timer.h"
#include "uaccess.h"
#include "unixsock.h"
#include "vfs.h"
#include "vmm.h"

#include <cstddef>
#include <cstring>
#include <new>

namespace {

bool tcp_in_rx_ns(const TcpSock* sock) {
  NetNamespace* rx = Ns::rx_net();
  return sock != nullptr &&
         (sock->net_ns() == nullptr || rx == nullptr || sock->net_ns() == rx);
}

constexpr size_t kTcpHdr = 20;
constexpr uint8_t kIpProtoTcp = 6;
constexpr uint8_t kFin = 0x01;
constexpr uint8_t kSyn = 0x02;
constexpr uint8_t kRst = 0x04;
constexpr uint8_t kPsh = 0x08;
constexpr uint8_t kAck = 0x10;
constexpr uint64_t kNsPerSec = 1000000000ull;

constexpr size_t kListenSlots = 256;
constexpr size_t kConnSlots = 1024;
constexpr uint16_t kEphemeralBase = 49152;
constexpr uint16_t kEphemeralEnd = 65535;

struct ListenSlot {
  uint16_t port = 0;
  TcpSock* sock = nullptr;
};

struct ConnSlot {
  uint32_t lip = 0;
  uint16_t lport = 0;
  uint32_t rip = 0;
  uint16_t rport = 0;
  TcpSock* sock = nullptr;
};

ListenSlot g_listen[kListenSlots]{};
ConnSlot g_conn[kConnSlots]{};
uint16_t g_ephemeral = kEphemeralBase;
uint32_t g_iss = 0x1000;

void wake_one(Thread* t) {
  if (t != nullptr && t->state == THREAD_WAITING) {
    scheduler.wake(*t);
  }
}

constexpr uintptr_t kTcpTagConn = 0;
constexpr uintptr_t kTcpTagAccept = 1;
constexpr uintptr_t kTcpTagRx = 2;
constexpr uintptr_t kTcpTagTx = 3;

void set_result(Thread* t, int64_t result) {
  if (t == nullptr) {
    return;
  }
  thread_complete_io(*t, result);
}

bool seq_lt(uint32_t a, uint32_t b) {
  return static_cast<int32_t>(a - b) < 0;
}

bool seq_le(uint32_t a, uint32_t b) {
  return static_cast<int32_t>(a - b) <= 0;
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

uint16_t be16(uint8_t const* p) {
  return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

/* MSS option, or 536 when the SYN carries none (RFC 1122). */
uint16_t parse_mss(std::span<const uint8_t> tcp, size_t doff) {
  uint16_t mss = 536;
  size_t i = kTcpHdr;
  while (i < doff) {
    uint8_t kind = tcp[i];
    if (kind == 0) {
      break;
    }
    if (kind == 1) {
      i++;
      continue;
    }
    if (i + 1 >= doff) {
      break;
    }
    uint8_t olen = tcp[i + 1];
    if (olen < 2 || i + olen > doff) {
      break;
    }
    if (kind == 2 && olen == 4) {
      mss = static_cast<uint16_t>((static_cast<unsigned>(tcp[i + 2]) << 8) |
                                  tcp[i + 3]);
      if (mss < 1) {
        mss = 536;
      }
    }
    i += olen;
  }
  return mss;
}

uint32_t be32(uint8_t const* p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

uint16_t csum_fold(uint32_t sum) {
  while ((sum >> 16) != 0) {
    sum = (sum & 0xffffu) + (sum >> 16);
  }
  return static_cast<uint16_t>(~sum);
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

uint16_t tcp_checksum(uint32_t src, uint32_t dst,
                      std::span<uint8_t const> seg) {
  uint32_t sum = 0;
  sum += (src >> 16) & 0xffffu;
  sum += src & 0xffffu;
  sum += (dst >> 16) & 0xffffu;
  sum += dst & 0xffffu;
  sum += kIpProtoTcp;
  sum += static_cast<uint16_t>(seg.size());
  sum = csum_add(sum, seg.data(), seg.size());
  return csum_fold(sum);
}

bool tcp4_checksum_ok(uint32_t src, uint32_t dst, std::span<uint8_t const> seg) {
  if (seg.size() < kTcpHdr) {
    return false;
  }
  /* TCP checksum 0 is illegal; a correct segment folds to 0. */
  if (seg[16] == 0 && seg[17] == 0) {
    return false;
  }
  uint32_t sum = 0;
  sum += (src >> 16) & 0xffffu;
  sum += src & 0xffffu;
  sum += (dst >> 16) & 0xffffu;
  sum += dst & 0xffffu;
  sum += kIpProtoTcp;
  sum += static_cast<uint16_t>(seg.size());
  sum = csum_add(sum, seg.data(), seg.size());
  return csum_fold(sum) == 0;
}

KStatus register_listen(uint16_t port, TcpSock* sock) {
  for (ListenSlot const& s : g_listen) {
    if (s.sock != nullptr && s.port == port &&
        s.sock->local_addr().family == sock->local_addr().family &&
        s.sock->net_ns() == sock->net_ns()) {
      return kerr(KError::Exist);
    }
  }
  for (ListenSlot& s : g_listen) {
    if (s.sock == nullptr) {
      s.port = port;
      s.sock = sock;
      return kok();
    }
  }
  return kerr(KError::Nomem);
}

void unregister_listen(TcpSock* sock) {
  for (ListenSlot& s : g_listen) {
    if (s.sock == sock) {
      s.sock = nullptr;
      s.port = 0;
    }
  }
}

KStatus register_conn(TcpSock* sock) {
  InetAddr const& l = sock->local_addr();
  InetAddr const& r = sock->peer_addr();
  for (ConnSlot const& s : g_conn) {
    if (s.sock != nullptr && s.sock->local_addr().port == l.port &&
        s.sock->peer_addr().port == r.port &&
        inet_eq(s.sock->local_addr(), l) && inet_eq(s.sock->peer_addr(), r) &&
        s.sock->net_ns() == sock->net_ns()) {
      return kerr(KError::Exist);
    }
  }
  for (ConnSlot& s : g_conn) {
    if (s.sock == nullptr) {
      s.lip = l.addr;
      s.lport = l.port;
      s.rip = r.addr;
      s.rport = r.port;
      s.sock = sock;
      return kok();
    }
  }
  return kerr(KError::Nomem);
}

void unregister_conn(TcpSock* sock) {
  for (ConnSlot& s : g_conn) {
    if (s.sock == sock) {
      s.sock = nullptr;
      s.lip = 0;
      s.lport = 0;
      s.rip = 0;
      s.rport = 0;
    }
  }
}

TcpSock* find_listen6(uint8_t const dst[16], uint16_t dst_port) {
  TcpSock* wild = nullptr;
  for (ListenSlot const& s : g_listen) {
    if (s.sock == nullptr || s.port != dst_port || !tcp_in_rx_ns(s.sock)) {
      continue;
    }
    if (!s.sock->matches_listen6(dst, dst_port)) {
      continue;
    }
    if (!ip6_is_unspec(s.sock->local_addr().addr6)) {
      return s.sock;
    }
    if (wild == nullptr) {
      wild = s.sock;
    }
  }
  return wild;
}

TcpSock* find_conn6(uint8_t const dst[16], uint16_t dst_port,
                    uint8_t const src[16], uint16_t src_port) {
  for (ConnSlot const& s : g_conn) {
    if (s.sock != nullptr && tcp_in_rx_ns(s.sock) &&
        s.sock->matches_conn6(dst, dst_port, src, src_port)) {
      return s.sock;
    }
  }
  return nullptr;
}

bool tcp6_checksum_ok(uint8_t const src[16], uint8_t const dst[16],
                      std::span<uint8_t const> seg) {
  if (seg.size() < kTcpHdr) {
    return false;
  }
  /* A correct checksum makes the pseudo-header sum of the whole segment 0. */
  return Ipv6::upper_checksum(src, dst, kIpProtoTcp, seg) == 0;
}

TcpSock* find_listen(uint32_t dst_ip, uint16_t dst_port) {
  TcpSock* wild = nullptr;
  for (ListenSlot const& s : g_listen) {
    if (s.sock == nullptr || s.port != dst_port || !tcp_in_rx_ns(s.sock)) {
      continue;
    }
    if (!s.sock->matches_listen(dst_ip, dst_port)) {
      continue;
    }
    if (s.sock->local_addr().addr != 0) {
      return s.sock;
    }
    if (wild == nullptr) {
      wild = s.sock;
    }
  }
  return wild;
}

TcpSock* find_conn(uint32_t dst_ip, uint16_t dst_port, uint32_t src_ip,
                   uint16_t src_port) {
  for (ConnSlot const& s : g_conn) {
    if (s.sock != nullptr && tcp_in_rx_ns(s.sock) &&
        s.sock->matches_conn(dst_ip, dst_port, src_ip, src_port)) {
      return s.sock;
    }
  }
  return nullptr;
}

}  // namespace

namespace Tcp {

void input(uint32_t src_ip, uint32_t dst_ip, std::span<const uint8_t> tcp) {
  if (tcp.size() < kTcpHdr || !tcp4_checksum_ok(src_ip, dst_ip, tcp)) {
    return;
  }
  size_t doff = static_cast<size_t>(tcp[12] >> 4) * 4u;
  if (doff < kTcpHdr || doff > tcp.size()) {
    return;
  }
  uint16_t src_port = be16(tcp.data());
  uint16_t dst_port = be16(tcp.data() + 2);
  uint32_t seq = be32(tcp.data() + 4);
  uint32_t ack = be32(tcp.data() + 8);
  uint8_t flags = tcp[13];
  uint16_t window = be16(tcp.data() + 14);
  auto payload = tcp.subspan(doff);
  uint16_t syn_mss = (flags & kSyn) != 0 ? parse_mss(tcp, doff) : 0;

  IrqSave lock;
  TcpSock* sock = find_conn(dst_ip, dst_port, src_ip, src_port);
  if (sock == nullptr && (flags & kSyn) != 0 && (flags & kAck) == 0) {
    sock = find_listen(dst_ip, dst_port);
  }
  if (sock == nullptr) {
    return;
  }
  InetAddr dst{};
  dst.family = DAVEOS_AF_INET;
  dst.addr = dst_ip;
  dst.port = dst_port;
  InetAddr src{};
  src.family = DAVEOS_AF_INET;
  src.addr = src_ip;
  src.port = src_port;
  sock->on_segment(dst, src, seq, ack, flags, window, payload, syn_mss);
}

void input6(uint8_t const src_ip[16], uint8_t const dst_ip[16],
            std::span<const uint8_t> tcp) {
  if (tcp.size() < kTcpHdr || !tcp6_checksum_ok(src_ip, dst_ip, tcp)) {
    return;
  }
  size_t doff = static_cast<size_t>(tcp[12] >> 4) * 4u;
  if (doff < kTcpHdr || doff > tcp.size()) {
    return;
  }
  uint16_t src_port = be16(tcp.data());
  uint16_t dst_port = be16(tcp.data() + 2);
  uint32_t seq = be32(tcp.data() + 4);
  uint32_t ack = be32(tcp.data() + 8);
  uint8_t flags = tcp[13];
  uint16_t window = be16(tcp.data() + 14);
  auto payload = tcp.subspan(doff);
  uint16_t syn_mss = (flags & kSyn) != 0 ? parse_mss(tcp, doff) : 0;

  IrqSave lock;
  TcpSock* sock = find_conn6(dst_ip, dst_port, src_ip, src_port);
  if (sock == nullptr && (flags & kSyn) != 0 && (flags & kAck) == 0) {
    sock = find_listen6(dst_ip, dst_port);
  }
  if (sock == nullptr) {
    return;
  }
  InetAddr dst{};
  dst.family = DAVEOS_AF_INET6;
  ip6_copy(dst.addr6, dst_ip);
  dst.port = dst_port;
  InetAddr src{};
  src.family = DAVEOS_AF_INET6;
  ip6_copy(src.addr6, src_ip);
  src.port = src_port;
  sock->on_segment(dst, src, seq, ack, flags, window, payload, syn_mss);
}

void service(uint64_t now_ns) { TcpSock::service_timers(now_ns); }

}  // namespace Tcp

std::unique_ptr<TcpSock> TcpSock::create() {
  std::unique_ptr<TcpSock> sock(new (std::nothrow) TcpSock());
  if (sock == nullptr) {
    return nullptr;
  }
  sock->rx_cap_ = DAVEOS_TCP_RX_DEFAULT;
  sock->rx_.reset(new (std::nothrow) uint8_t[sock->rx_cap_]());
  if (sock->rx_ == nullptr) {
    return nullptr;
  }
  memacct::heap_add(memacct::HeapUse::Net, sock->rx_cap_);
  sock->tx_.reset(new (std::nothrow) uint8_t[kTxUnacked]);
  if (sock->tx_ == nullptr) {
    memacct::heap_sub(memacct::HeapUse::Net, sock->rx_cap_);
    return nullptr;
  }
  memacct::heap_add(memacct::HeapUse::Net, kTxUnacked);
  sock->snd_wnd_ = static_cast<uint16_t>(
      sock->rx_cap_ > 0xffffu ? 0xffffu : sock->rx_cap_);
  sock->handshake_.reserve(64);
  sock->accept_q_.reserve(64);
  sock->set_net_ns(Ns::current_net());
  return sock;
}

TcpSock::~TcpSock() {
  if (rx_) {
    memacct::heap_sub(memacct::HeapUse::Net, rx_cap_);
  }
  if (tx_) {
    memacct::heap_sub(memacct::HeapUse::Net, kTxUnacked);
  }
  IrqSave lock;
  if (state_ == State::Listen) {
    unregister_listen(this);
  }
  unregister_conn(this);
  if (state_ == State::Established || state_ == State::CloseWait ||
      state_ == State::FinWait1 || state_ == State::FinWait2 ||
      state_ == State::SynSent || state_ == State::SynReceived) {
    (void)send_seg(kRst | kAck, snd_nxt_, {});
  }
  handshake_.clear();
  accept_q_.clear();
  if (conn_wait_ != nullptr) {
    set_result(conn_wait_, -1);
    wake_one(conn_wait_);
    conn_wait_ = nullptr;
  }
  if (tx_wait_ != nullptr) {
    set_result(tx_wait_, -1);
    wake_one(tx_wait_);
    tx_wait_ = nullptr;
    tx_proc_ = nullptr;
    tx_buf_ = 0;
    tx_req_ = 0;
  }
  if (rx_wait_ != nullptr) {
    set_result(rx_wait_, -1);
    wake_one(rx_wait_);
    rx_wait_ = nullptr;
    rx_proc_ = nullptr;
    rx_buf_ = 0;
    rx_req_ = 0;
  }
  if (accept_wait_ != nullptr) {
    set_result(accept_wait_, -1);
    wake_one(accept_wait_);
    accept_wait_ = nullptr;
    accept_proc_ = nullptr;
  }
  pollers_.wake_all();
  state_ = State::Closed;
}

bool TcpSock::matches_listen(uint32_t dst_ip, uint16_t dst_port) const {
  if (local_.family != DAVEOS_AF_INET || state_ != State::Listen ||
      local_.port != dst_port) {
    return false;
  }
  return local_.addr == 0 || local_.addr == dst_ip;
}

bool TcpSock::matches_listen6(uint8_t const dst[16], uint16_t dst_port) const {
  if (local_.family != DAVEOS_AF_INET6 || state_ != State::Listen ||
      local_.port != dst_port) {
    return false;
  }
  return ip6_is_unspec(local_.addr6) || ip6_eq(local_.addr6, dst);
}

bool TcpSock::matches_conn(uint32_t dst_ip, uint16_t dst_port, uint32_t src_ip,
                           uint16_t src_port) const {
  if (local_.family != DAVEOS_AF_INET || local_.port != dst_port ||
      peer_.port != src_port || peer_.addr != src_ip) {
    return false;
  }
  return local_.addr == 0 || local_.addr == dst_ip;
}

bool TcpSock::matches_conn6(uint8_t const dst[16], uint16_t dst_port,
                            uint8_t const src[16], uint16_t src_port) const {
  if (local_.family != DAVEOS_AF_INET6 || local_.port != dst_port ||
      peer_.port != src_port || !ip6_eq(peer_.addr6, src)) {
    return false;
  }
  return ip6_is_unspec(local_.addr6) || ip6_eq(local_.addr6, dst);
}

uint16_t TcpSock::alloc_ephemeral() {
  for (uint16_t n = 0; n < (kEphemeralEnd - kEphemeralBase + 1); n++) {
    uint16_t candidate = g_ephemeral;
    if (g_ephemeral == kEphemeralEnd) {
      g_ephemeral = kEphemeralBase;
    } else {
      g_ephemeral = static_cast<uint16_t>(g_ephemeral + 1);
    }
    bool used = false;
    for (ListenSlot const& s : g_listen) {
      if (s.sock != nullptr && s.port == candidate) {
        used = true;
        break;
      }
    }
    for (ConnSlot const& s : g_conn) {
      if (s.sock != nullptr && s.lport == candidate) {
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

KStatus TcpSock::ensure_bound() {
  if (bound_) {
    return kok();
  }
  InetAddr any{};
  any.family = local_.family;
  return bind(any);
}

KStatus TcpSock::bind(const InetAddr& addr) {
  if (!inet_is_any(addr) && !Ns::can_route(net_ns(), addr)) {
    return kerr(KError::Acces);
  }
  IrqSave lock;
  if (bound_ || state_ != State::Closed) {
    return kerr(KError::Inval);
  }
  if (addr.family != local_.family) {
    return kerr(KError::Inval);
  }
  uint16_t port = addr.port;
  if (port == 0) {
    port = alloc_ephemeral();
    if (port == 0) {
      return kerr(KError::Nomem);
    }
  }
  local_.addr = addr.addr;
  ip6_copy(local_.addr6, addr.addr6);
  local_.port = port;
  bound_ = true;
  return kok();
}


KStatus TcpSock::set_rcvbuf(size_t bytes) {
  if (bytes < 4096) {
    bytes = 4096;
  }
  if (bytes > DAVEOS_TCP_RX_MAX) {
    bytes = DAVEOS_TCP_RX_MAX;
  }
  IrqSave lock;
  if (bytes == rx_cap_) {
    return kok();
  }
  if (rx_len_ > bytes) {
    return kerr(KError::Inval);
  }
  auto neu = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[bytes]());
  if (!neu) {
    return kerr(KError::Nomem);
  }
  for (size_t i = 0; i < rx_len_; i++) {
    neu[i] = rx_[(rx_head_ + i) % rx_cap_];
  }
  memacct::heap_sub(memacct::HeapUse::Net, rx_cap_);
  memacct::heap_add(memacct::HeapUse::Net, bytes);
  rx_ = std::move(neu);
  rx_cap_ = bytes;
  rx_head_ = 0;
  snd_wnd_ = static_cast<uint16_t>(bytes > 0xffffu ? 0xffffu : bytes);
  return kok();
}

TcpSock::Keepalive TcpSock::keepalive() const {
  IrqSave lock;
  return keepalive_;
}

void TcpSock::set_keepalive(bool enabled) {
  IrqSave lock;
  if (keepalive_.enabled != enabled) {
    keepalive_.enabled = enabled;
    reset_keepalive();
  }
}

KStatus TcpSock::set_keepalive_option(int optname, int value) {
  IrqSave lock;
  if (value < 1 || value > (optname == DAVEOS_TCP_KEEPCNT ? 127 : 32767)) {
    return kerr(KError::Inval);
  }
  int* option = nullptr;
  switch (optname) {
    case DAVEOS_TCP_KEEPIDLE:
      option = &keepalive_.idle_sec;
      break;
    case DAVEOS_TCP_KEEPINTVL:
      option = &keepalive_.interval_sec;
      break;
    case DAVEOS_TCP_KEEPCNT:
      option = &keepalive_.count;
      break;
    default:
      return kerr(KError::Inval);
  }
  if (*option != value) {
    *option = value;
    reset_keepalive();
  }
  return kok();
}

KStatus TcpSock::listen(int backlog) {
  IrqSave lock;
  if (!bound_ || state_ != State::Closed) {
    return kerr(KError::Inval);
  }
  if (backlog < 1) {
    backlog = 1;
  }
  if (backlog > static_cast<int>(DAVEOS_TCP_BACKLOG_MAX)) {
    backlog = static_cast<int>(DAVEOS_TCP_BACKLOG_MAX);
  }
  if (auto st = register_listen(local_.port, this); !st) {
    return st;
  }
  backlog_ = backlog;
  state_ = State::Listen;
  return kok();
}

int TcpSock::take_so_error() {
  IrqSave lock;
  int const err = so_error_;
  so_error_ = 0;
  return err;
}

void TcpSock::wake_conn() {
  if (conn_wait_ != nullptr) {
    Thread* w = conn_wait_;
    conn_wait_ = nullptr;
    int64_t result = 0;
    if (state_ != State::Established) {
      result = so_error_ != 0 ? -static_cast<int64_t>(so_error_)
                              : -static_cast<int64_t>(DAVEOS_ECONNREFUSED);
    }
    set_result(w, result);
    wake_one(w);
  }
  pollers_.wake_all();
}

int64_t TcpSock::copy_rx_out(uintptr_t user_buf, size_t len) {
  size_t n = rx_len_ < len ? rx_len_ : len;
  for (size_t i = 0; i < n; i++) {
    uint8_t b = rx_[rx_head_];
    rx_head_ = (rx_head_ + 1) % rx_cap_;
    rx_len_--;
    if (!UAccess::copyout(user_buf + i, &b, 1)) {
      return -1;
    }
  }
  return static_cast<int64_t>(n);
}

size_t TcpSock::push_rx(std::span<const uint8_t> payload) {
  size_t space = rx_cap_ - rx_len_;
  size_t n = payload.size() < space ? payload.size() : space;
  for (size_t i = 0; i < n; i++) {
    rx_[(rx_head_ + rx_len_) % rx_cap_] = payload[i];
    rx_len_++;
  }
  rcv_nxt_ += static_cast<uint32_t>(n);
  return n;
}

void TcpSock::accept_fin() {
  if (peer_fin_) {
    return;
  }
  rcv_nxt_++;
  peer_fin_ = true;
  (void)send_seg(kAck, snd_nxt_, {});
  if (state_ == State::Established) {
    state_ = State::CloseWait;
  } else if (state_ == State::FinWait1 || state_ == State::FinWait2) {
    state_ = State::TimeWait;
  }
  wake_rx();
}

void TcpSock::queue_ooo(uint32_t seq, std::span<const uint8_t> payload, bool fin) {
  if (payload.empty() && !fin) {
    return;
  }
  constexpr size_t kOooMax = 48;
  if (ooo_.size() >= kOooMax) {
    return;
  }
  OooSeg seg;
  seg.seq = seq;
  seg.data.assign(payload.begin(), payload.end());
  seg.fin = fin;
  ooo_.push_back(std::move(seg));
}

void TcpSock::drain_ooo() {
  bool progress = true;
  while (progress) {
    progress = false;
    for (size_t i = 0; i < ooo_.size(); i++) {
      OooSeg& seg = ooo_[i];
      uint32_t end = seg.seq + static_cast<uint32_t>(seg.data.size());
      if (seq_le(end, rcv_nxt_) && !(seg.fin && end == rcv_nxt_)) {
        ooo_.erase(ooo_.begin() + static_cast<std::ptrdiff_t>(i));
        progress = true;
        break;
      }
      if (seq_lt(seg.seq, rcv_nxt_) && seq_lt(rcv_nxt_, end)) {
        uint32_t skip = rcv_nxt_ - seg.seq;
        seg.data.erase(seg.data.begin(),
                       seg.data.begin() + static_cast<std::ptrdiff_t>(skip));
        seg.seq = rcv_nxt_;
      }
      if (seg.seq != rcv_nxt_) {
        if (seg.fin && seg.data.empty() && seg.seq == rcv_nxt_) {
          ooo_.erase(ooo_.begin() + static_cast<std::ptrdiff_t>(i));
          accept_fin();
          progress = true;
          break;
        }
        continue;
      }
      if (rx_cap_ == rx_len_ && !seg.data.empty()) {
        continue;
      }
      size_t n = push_rx(seg.data);
      if (n < seg.data.size()) {
        seg.data.erase(seg.data.begin(),
                       seg.data.begin() + static_cast<std::ptrdiff_t>(n));
        seg.seq = rcv_nxt_;
        progress = n > 0;
        break;
      }
      bool fin = seg.fin;
      ooo_.erase(ooo_.begin() + static_cast<std::ptrdiff_t>(i));
      if (fin) {
        accept_fin();
      }
      progress = true;
      break;
    }
  }
}

void TcpSock::wake_rx() {
  if (rx_wait_ != nullptr) {
    Thread* w = rx_wait_;
    Process* proc = rx_proc_;
    uintptr_t buf = rx_buf_;
    size_t req = rx_req_;
    rx_wait_ = nullptr;
    rx_proc_ = nullptr;
    rx_buf_ = 0;
    rx_req_ = 0;

    int64_t result = 0;
    if (rx_len_ > 0 && proc != nullptr && req > 0) {
      Process* saved = Process::current;
      Process::current = proc;
      if (proc->as.root != nullptr) {
        proc->as.activate();
      }
      result = copy_rx_out(buf, req);
      Process::current = saved;
      if (saved != nullptr && saved->as.root != nullptr) {
        saved->as.activate();
      } else {
        AddrSpace::activate_kernel();
      }
    } else if (so_error_ != 0) {
      result = -static_cast<int64_t>(so_error_);
    } else if (peer_fin_ || state_ == State::CloseWait ||
               state_ == State::Closed || state_ == State::TimeWait) {
      result = 0;
    } else {
      /* Spurious wake with no data — return Again-as-0 would EOF; keep waiting
       * is wrong once we cleared rx_wait_. Treat as 0 only on FIN. */
      result = 0;
    }
    set_result(w, result);
    wake_one(w);
  }
  pollers_.wake_all();
}

void TcpSock::wake_tx() {
  if (tx_wait_ == nullptr) {
    return;
  }
  if (so_error_ != 0 ||
      (state_ != State::Established && state_ != State::CloseWait)) {
    Thread* w = tx_wait_;
    tx_wait_ = nullptr;
    tx_proc_ = nullptr;
    tx_buf_ = 0;
    tx_req_ = 0;
    int64_t result = so_error_ != 0 ? -static_cast<int64_t>(so_error_)
                                    : -static_cast<int64_t>(DAVEOS_EPIPE);
    set_result(w, result);
    wake_one(w);
    pollers_.wake_all();
    return;
  }
  if (tx_len_ >= kTxUnacked) {
    return;
  }
  Thread* w = tx_wait_;
  tx_wait_ = nullptr;
  tx_proc_ = nullptr;
  tx_buf_ = 0;
  tx_req_ = 0;
  /* Retry the write in thread context so IRQ path does not nest sends. */
  set_result(w, k_io_block_errno);
  wake_one(w);
  pollers_.wake_all();
}

void TcpSock::wake_accept() {
  if (accept_wait_ != nullptr) {
    Thread* w = accept_wait_;
    Process* proc = accept_proc_;
    accept_wait_ = nullptr;
    accept_proc_ = nullptr;
    if (!accept_q_.empty() && proc != nullptr) {
      auto child = std::move(accept_q_[0]);
      for (size_t i = 1; i < accept_q_.size(); i++) {
        accept_q_[i - 1] = std::move(accept_q_[i]);
      }
      accept_q_.pop_back();
      int64_t fd_result = -1;
      auto f = File::open_tcp(std::move(child));
      if (f) {
        auto installed = proc->fds.adopt_file(f.release());
        if (installed) {
          fd_result = *installed;
        }
      }
      set_result(w, fd_result);
      wake_one(w);
      pollers_.wake_all();
      return;
    }
    set_result(w, -1);
    wake_one(w);
  }
  pollers_.wake_all();
}

void TcpSock::queue_established(std::unique_ptr<TcpSock> child) {
  if (accept_q_.size() >= static_cast<size_t>(backlog_) ||
      accept_q_.size() >= DAVEOS_TCP_BACKLOG_MAX) {
    (void)child->send_seg(kRst | kAck, child->snd_nxt_, {});
    return;
  }
  accept_q_.push_back(std::move(child));
  wake_accept();
}

std::unique_ptr<TcpSock> TcpSock::take_handshake(InetAddr const& peer) {
  for (size_t i = 0; i < handshake_.size(); i++) {
    TcpSock* c = handshake_[i].get();
    if (c != nullptr && c->peer_.port == peer.port &&
        inet_eq(c->peer_, peer)) {
      auto out = std::move(handshake_[i]);
      for (size_t j = i + 1; j < handshake_.size(); j++) {
        handshake_[j - 1] = std::move(handshake_[j]);
      }
      handshake_.pop_back();
      return out;
    }
  }
  return {};
}

KStatus TcpSock::send_seg(uint8_t flags, uint32_t seq,
                          std::span<const uint8_t> payload,
                          uint32_t timeout_ms) {
  // A timer can interrupt an unrelated process. Scope the per-CPU receive
  // namespace to synchronous loopback only, never across an ARP wait.
  std::optional<Ns::RxNetGuard> loopback;
  if (peer_.family == DAVEOS_AF_INET6 ? ip6_is_loopback(peer_.addr6)
                                      : Addr4{peer_.addr}.loopback()) {
    loopback.emplace(net_ns());
  }
  size_t const opt_len = (flags & kSyn) != 0 ? 4 : 0;
  if (kTcpHdr + opt_len + payload.size() > kTcpHdr + DAVEOS_TCP_MSS + 4) {
    return kerr(KError::Inval);
  }
  uint8_t seg[kTcpHdr + DAVEOS_TCP_MSS + 4];
  size_t len = kTcpHdr + opt_len + payload.size();
  std::memset(seg, 0, len);
  put_be16(seg + 0, local_.port);
  put_be16(seg + 2, peer_.port);
  put_be32(seg + 4, seq);
  put_be32(seg + 8, rcv_nxt_);
  seg[12] = static_cast<uint8_t>(((kTcpHdr + opt_len) / 4) << 4);
  seg[13] = flags;
  size_t avail = rx_cap_ - rx_len_;
  uint16_t win = avail > 0xffffu ? 0xffffu : static_cast<uint16_t>(avail);
  put_be16(seg + 14, win);
  if (opt_len != 0) {
    size_t adv = local_.family == DAVEOS_AF_INET6 ? 1440 : DAVEOS_TCP_MSS;
    seg[kTcpHdr + 0] = 2;
    seg[kTcpHdr + 1] = 4;
    seg[kTcpHdr + 2] = static_cast<uint8_t>(adv >> 8);
    seg[kTcpHdr + 3] = static_cast<uint8_t>(adv);
  }
  if (payload.size() > 0) {
    std::memcpy(seg + kTcpHdr + opt_len, payload.data(), payload.size());
  }
  if (local_.family == DAVEOS_AF_INET6) {
    if (payload.size() > 1440) {
      return kerr(KError::Inval);
    }
    uint8_t src[16]{};
    if (ip6_is_unspec(local_.addr6)) {
      if (!Ipv6::choose_source(peer_.addr6, src)) {
        return kerr(KError::Inval);
      }
    } else {
      ip6_copy(src, local_.addr6);
    }
    put_be16(seg + 16, 0);
    uint16_t sum = Ipv6::upper_checksum(src, peer_.addr6, kIpProtoTcp, {seg, len});
    if (sum == 0) {
      sum = 0xffff;
    }
    put_be16(seg + 16, sum);
    return Ipv6::send(src, peer_.addr6, kIpProtoTcp, {seg, len});
  }
  uint32_t csum_src = local_.addr;
  if (csum_src == 0) {
    if ((peer_.addr & 0xff000000u) == 0x7f000000u) {
      csum_src = 0x7f000001u;
    } else if (!Ipv4::choose_source(peer_.addr, &csum_src)) {
      return kerr(KError::Inval);
    }
    local_.addr = csum_src;
  }
  put_be16(seg + 16, 0);
  put_be16(seg + 16, tcp_checksum(csum_src, peer_.addr, {seg, len}));
  return Ipv4::send(csum_src, peer_.addr, kIpProtoTcp, {seg, len}, timeout_ms);
}

void TcpSock::fail_connection(int error) {
  so_error_ = error;
  state_ = State::Closed;
  unregister_conn(this);
  reset_keepalive();
  tx_len_ = 0;
  tx_sent_ns_ = 0;
  ooo_.clear();
  wake_conn();
  wake_rx();
  wake_tx();
}

void TcpSock::on_segment(InetAddr const& dst, InetAddr const& src, uint32_t seq,
                         uint32_t ack, uint8_t flags, uint16_t window,
                         std::span<const uint8_t> payload, uint16_t syn_mss) {
  if ((flags & kRst) != 0) {
    if (state_ == State::SynSent || state_ == State::SynReceived ||
        state_ == State::Established || state_ == State::CloseWait ||
        state_ == State::FinWait1 || state_ == State::FinWait2) {
      fail_connection(state_ == State::SynSent || state_ == State::SynReceived
                          ? DAVEOS_ECONNREFUSED
                          : DAVEOS_ECONNRESET);
    }
    return;
  }

  if (state_ == State::Listen) {
    if ((flags & kSyn) == 0 || (flags & kAck) != 0) {
      return;
    }
    if (handshake_.size() + accept_q_.size() >=
        static_cast<size_t>(backlog_)) {
      return;
    }
    auto child = TcpSock::create();
    if (!child) {
      return;
    }
    child->set_net_ns(net_ns());
    child->keepalive_ = keepalive_;
    child->bound_ = true;
    child->set_family(local_.family);
    if (inet_is_any(local_)) {
      child->local_ = dst;
      child->local_.family = local_.family;
      child->local_.port = local_.port;
    } else {
      child->local_ = local_;
    }
    child->peer_ = src;
    child->iss_ = g_iss;
    g_iss += 0x1000;
    child->irs_ = seq;
    child->rcv_nxt_ = seq + 1;
    child->snd_una_ = child->iss_;
    child->snd_nxt_ = child->iss_ + 1;
    child->snd_wnd_ = window;
    if (syn_mss != 0) {
      child->peer_mss_ = syn_mss;
    }
    child->state_ = State::SynReceived;
    if (auto st = register_conn(child.get()); !st) {
      return;
    }
    /* A nested final ACK can transfer or destroy the child during send. */
    TcpSock* raw = child.get();
    if (handshake_.size() >= DAVEOS_TCP_BACKLOG_MAX) {
      unregister_conn(raw);
      return;
    }
    raw->tx_sent_ns_ = timer.monotonic_ns();
    handshake_.push_back(std::move(child));
    if (auto st = raw->send_seg(kSyn | kAck, raw->iss_, {}); !st) {
      (void)take_handshake(src);
    }
    return;
  }

  if (state_ == State::SynSent) {
    if ((flags & kSyn) != 0 && (flags & kAck) != 0) {
      if (ack != iss_ + 1) {
        (void)send_seg(kRst, ack, {});
        return;
      }
      irs_ = seq;
      rcv_nxt_ = seq + 1;
      snd_una_ = ack;
      forget_acked(ack);
      snd_wnd_ = window;
      if (syn_mss != 0) {
        peer_mss_ = syn_mss;
      }
      state_ = State::Established;
      reset_keepalive();
      (void)send_seg(kAck, snd_nxt_, {});
      wake_conn();
      return;
    }
    if ((flags & kSyn) != 0) {
      irs_ = seq;
      rcv_nxt_ = seq + 1;
      if (syn_mss != 0) {
        peer_mss_ = syn_mss;
      }
      (void)send_seg(kSyn | kAck, iss_, {});
      state_ = State::SynReceived;
      tx_sent_ns_ = timer.monotonic_ns();
      return;
    }
    return;
  }

  bool const advances_ack = (flags & kAck) != 0 && seq_lt(snd_una_, ack) &&
                            seq_le(ack, snd_nxt_);
  if ((flags & kAck) != 0) {
    if (advances_ack) {
      snd_una_ = ack;
      forget_acked(ack);
    }
    snd_wnd_ = window;
  }

  if (state_ == State::SynReceived) {
    if ((flags & kSyn) != 0) {
      /* Retransmitted SYN (e.g. after ARP miss on SYN-ACK). */
      (void)send_seg(kSyn | kAck, iss_, {});
      return;
    }
    if ((flags & kAck) != 0 && ack == iss_ + 1) {
      state_ = State::Established;
      reset_keepalive();
      TcpSock* ln = nullptr;
      if (local_.family == DAVEOS_AF_INET6) {
        ln = find_listen6(local_.addr6, local_.port);
        if (ln == nullptr) {
          uint8_t any[16]{};
          ln = find_listen6(any, local_.port);
        }
      } else {
        ln = find_listen(local_.addr, local_.port);
        if (ln == nullptr) {
          ln = find_listen(0, local_.port);
        }
      }
      if (ln != nullptr) {
        auto self = ln->take_handshake(peer_);
        if (self) {
          ln->queue_established(std::move(self));
        }
      }
      return;
    }
    return;
  }

  if (state_ != State::Established && state_ != State::CloseWait &&
      state_ != State::FinWait1 && state_ != State::FinWait2) {
    return;
  }

  /* An idle peer probes one byte before RCV.NXT. Reply even if we don't
   * probe ourselves. A normal duplicate ACK resets the timer without
   * advancing SND.UNA or generating another ACK. */
  const bool fin = (flags & kFin) != 0;
  if ((flags & (kAck | kSyn)) == kAck && seq_le(snd_una_, ack) &&
      seq_le(ack, snd_nxt_)) {
    bool probe = seq == rcv_nxt_ - 1 && payload.empty() && !fin;
    if (keepalive_.enabled && (seq == rcv_nxt_ || probe || advances_ack)) {
      reset_keepalive();
    }
    if (probe) {
      (void)send_seg(kAck, snd_nxt_, {});
      return;
    }
  }
  if (payload.size() > 0 || fin) {
    uint32_t seg_seq = seq;
    std::span<const uint8_t> data = payload;
    bool seg_fin = fin;
    if (seq_lt(seg_seq, rcv_nxt_)) {
      uint32_t skip = rcv_nxt_ - seg_seq;
      if (skip > data.size()) {
        data = {};
        seg_fin = false;
      } else if (skip == data.size()) {
        data = {};
        seg_seq = rcv_nxt_;
      } else {
        data = data.subspan(skip);
        seg_seq = rcv_nxt_;
      }
    }
    if (seg_seq == rcv_nxt_) {
      size_t n = 0;
      if (!data.empty()) {
        n = push_rx(data);
        if (n < data.size()) {
          queue_ooo(rcv_nxt_, data.subspan(n), false);
        }
      }
      drain_ooo();
      (void)send_seg(kAck, snd_nxt_, {});
      if (n > 0 || !data.empty()) {
        wake_rx();
      }
      if (seg_fin && n == data.size()) {
        if (ooo_.empty()) {
          accept_fin();
        } else {
          queue_ooo(rcv_nxt_, {}, true);
          drain_ooo();
        }
      } else if (seg_fin && n < data.size()) {
        queue_ooo(seq + static_cast<uint32_t>(payload.size()), {}, true);
      }
    } else if (seq_lt(rcv_nxt_, seg_seq) || seg_fin) {
      queue_ooo(seg_seq, data, seg_fin);
      (void)send_seg(kAck, snd_nxt_, {});
    } else {
      (void)send_seg(kAck, snd_nxt_, {});
    }
  }

  if (state_ == State::FinWait1 && (flags & kAck) != 0 && ack == snd_nxt_) {
    state_ = State::FinWait2;
  }
  if (state_ == State::LastAck && (flags & kAck) != 0 && ack == snd_nxt_) {
    state_ = State::Closed;
    unregister_conn(this);
  }
}

KStatus TcpSock::connect(const InetAddr& addr) {
  if (!Ns::can_route(net_ns(), addr) || net_ns() != Ns::current_net()) {
    return kerr(KError::Acces);
  }
  if (addr.port == 0) {
    return kerr(KError::Inval);
  }
  if (auto st = ensure_bound(); !st) {
    return st;
  }
  {
    IrqSave lock;
    if (state_ != State::Closed) {
      return kerr(KError::Inval);
    }
    if (addr.family != local_.family) {
      return kerr(KError::Inval);
    }
    peer_ = addr;
    if (local_.family == DAVEOS_AF_INET6) {
      if (ip6_is_unspec(local_.addr6) && ip6_is_loopback(addr.addr6)) {
        local_.addr6[15] = 1;
      }
    } else if (local_.addr == 0) {
      if ((addr.addr & 0xff000000u) == 0x7f000000u) {
        local_.addr = 0x7f000001u;
      } else if (!Ipv4::choose_source(addr.addr, &local_.addr)) {
        return kerr(KError::Inval);
      }
    }
    iss_ = g_iss;
    g_iss += 0x1000;
    snd_una_ = iss_;
    snd_nxt_ = iss_ + 1;
    rcv_nxt_ = 0;
    so_error_ = 0;
    state_ = State::SynSent;
    if (auto st = register_conn(this); !st) {
      state_ = State::Closed;
      return st;
    }
  }
  /* Connect runs in syscall context, so ARP may wait. RX replies stay
   * non-blocking (timeout 0) because they can nest under IrqSave. */
  if (auto st = send_seg(kSyn, iss_, {}, 1000); !st) {
    IrqSave lock;
    unregister_conn(this);
    state_ = State::Closed;
    return st;
  }
  {
    IrqSave lock;
    tx_sent_ns_ = timer.monotonic_ns();
    if (state_ == State::Established) {
      return kok();
    }
    if (state_ == State::Closed) {
      return kerr(so_error_ == DAVEOS_ECONNRESET ? KError::ConnReset
                                                 : KError::ConnRefused);
    }
    if (conn_wait_ != nullptr || io_nonblock_now() || scheduler.current == nullptr ||
        Process::current == nullptr) {
      return kerr(KError::Again);
    }
    conn_wait_ = scheduler.current;
    thread_arm_io_cancel(*scheduler.current, &TcpSock::cancel_wait_io, this,
                         kTcpTagConn);
    scheduler.current->state = THREAD_WAITING;
    thread_apply_sock_timeout();
    return kerr(KError::IoBlock);
  }
}

bool TcpSock::cancel_wait_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* self = static_cast<TcpSock*>(ctx);
  IrqSave lock;
  switch (t->io_cancel_tag) {
    case kTcpTagConn:
      if (self->conn_wait_ == t) {
        self->conn_wait_ = nullptr;
        return true;
      }
      return false;
    case kTcpTagAccept:
      if (self->accept_wait_ == t) {
        self->accept_wait_ = nullptr;
        self->accept_proc_ = nullptr;
        return true;
      }
      return false;
    case kTcpTagRx:
      if (self->rx_wait_ == t) {
        self->rx_wait_ = nullptr;
        self->rx_proc_ = nullptr;
        self->rx_buf_ = 0;
        self->rx_req_ = 0;
        return true;
      }
      return false;
    case kTcpTagTx:
      if (self->tx_wait_ == t) {
        self->tx_wait_ = nullptr;
        self->tx_proc_ = nullptr;
        self->tx_buf_ = 0;
        self->tx_req_ = 0;
        return true;
      }
      return false;
    default:
      return false;
  }
}

KResult<std::unique_ptr<TcpSock>> TcpSock::accept() {
  IrqSave lock;
  if (state_ != State::Listen) {
    return kerr_t<std::unique_ptr<TcpSock>>(KError::Inval);
  }
  if (!accept_q_.empty()) {
    auto child = std::move(accept_q_[0]);
    for (size_t i = 1; i < accept_q_.size(); i++) {
      accept_q_[i - 1] = std::move(accept_q_[i]);
    }
    accept_q_.pop_back();
    return child;
  }
  if (accept_wait_ != nullptr || io_nonblock_now() || scheduler.current == nullptr ||
      Process::current == nullptr) {
    return kerr_t<std::unique_ptr<TcpSock>>(KError::Again);
  }
  accept_wait_ = scheduler.current;
  accept_proc_ = Process::current;
  thread_arm_io_cancel(*scheduler.current, &TcpSock::cancel_wait_io, this,
                       kTcpTagAccept);
  scheduler.current->state = THREAD_WAITING;
  thread_apply_sock_timeout();
  return kerr_t<std::unique_ptr<TcpSock>>(KError::IoBlock);
}

KStatus TcpSock::shutdown(int how) {
  IrqSave lock;
  if (how == DAVEOS_SHUT_RD || how == DAVEOS_SHUT_RDWR) {
    shut_rd_ = true;
    wake_rx();
  }
  if (how == DAVEOS_SHUT_WR || how == DAVEOS_SHUT_RDWR) {
    shut_wr_ = true;
    if (state_ == State::Established) {
      (void)send_seg(kFin | kAck, snd_nxt_, {});
      snd_nxt_++;
      state_ = State::FinWait1;
    } else if (state_ == State::CloseWait) {
      (void)send_seg(kFin | kAck, snd_nxt_, {});
      snd_nxt_++;
      state_ = State::LastAck;
    }
  }
  return kok();
}

KResult<int64_t> TcpSock::read(uintptr_t user_buf, size_t len) {
  IrqSave lock;
  if (shut_rd_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  drain_ooo();
  if (so_error_ != 0 && rx_len_ == 0) {
    if (so_error_ == DAVEOS_ETIMEDOUT) {
      so_error_ = 0;
      return kerr_t<int64_t>(KError::TimedOut);
    }
    return kerr_t<int64_t>(so_error_ == DAVEOS_ECONNRESET ? KError::ConnReset
                                                         : KError::ConnRefused);
  }
  if (rx_len_ > 0) {
    size_t prev_avail = rx_cap_ - rx_len_;
    int64_t n = copy_rx_out(user_buf, len);
    if (n < 0) {
      return kerr_t<int64_t>(KError::Fault);
    }
    drain_ooo();
    size_t new_avail = rx_cap_ - rx_len_;
    if (prev_avail < DAVEOS_TCP_MSS && new_avail >= DAVEOS_TCP_MSS &&
        (state_ == State::Established || state_ == State::FinWait1 ||
         state_ == State::FinWait2)) {
      (void)send_seg(kAck, snd_nxt_, {});
    }
    return n;
  }
  if ((peer_fin_ || state_ == State::CloseWait || state_ == State::Closed ||
       state_ == State::TimeWait) &&
      ooo_.empty()) {
    return static_cast<int64_t>(0);
  }
  if (state_ != State::Established && state_ != State::FinWait1 &&
      state_ != State::FinWait2) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (rx_wait_ != nullptr || io_nonblock_now() || scheduler.current == nullptr ||
      Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Again);
  }
  rx_wait_ = scheduler.current;
  rx_proc_ = Process::current;
  rx_buf_ = user_buf;
  rx_req_ = len;
  thread_arm_io_cancel(*scheduler.current, &TcpSock::cancel_wait_io, this,
                       kTcpTagRx);
  scheduler.current->state = THREAD_WAITING;
  thread_apply_sock_timeout();
  return kerr_t<int64_t>(KError::IoBlock);
}

size_t TcpSock::send_mss() const {
  size_t mss = peer_mss_ == 0 ? 536 : peer_mss_;
  size_t cap = local_.family == DAVEOS_AF_INET6 ? 1440 : DAVEOS_TCP_MSS;
  if (mss > cap) {
    mss = cap;
  }
  return mss;
}

void TcpSock::remember_tx(uint32_t seq, std::span<const uint8_t> payload) {
  if (tx_ == nullptr || payload.empty()) {
    return;
  }
  if (tx_len_ == 0) {
    tx_seq_ = seq;
  } else if (seq != tx_seq_ + static_cast<uint32_t>(tx_len_)) {
    tx_len_ = 0;
    tx_seq_ = seq;
  }
  if (tx_len_ + payload.size() > kTxUnacked) {
    return;
  }
  std::memcpy(tx_.get() + tx_len_, payload.data(), payload.size());
  tx_len_ += payload.size();
  tx_sent_ns_ = timer.monotonic_ns();
}

void TcpSock::forget_acked(uint32_t ack) {
  if (tx_ == nullptr || tx_len_ == 0) {
    return;
  }
  int32_t dist = static_cast<int32_t>(ack - tx_seq_);
  if (dist <= 0) {
    return;
  }
  size_t drop = static_cast<uint32_t>(dist);
  if (drop > tx_len_) {
    drop = tx_len_;
  }
  std::memmove(tx_.get(), tx_.get() + drop, tx_len_ - drop);
  tx_len_ -= drop;
  tx_seq_ += static_cast<uint32_t>(drop);
  if (tx_len_ > 0) {
    tx_sent_ns_ = timer.monotonic_ns();
  }
  wake_tx();
  pollers_.wake_all();
}

void TcpSock::retransmit_due(uint64_t now_ns) {
  constexpr uint64_t kRtoNs = kNsPerSec;
  if (tx_sent_ns_ == 0 || now_ns < tx_sent_ns_ + kRtoNs) {
    return;
  }
  if (state_ == State::SynSent) {
    tx_sent_ns_ = now_ns;
    (void)send_seg(kSyn, iss_, {});
    return;
  }
  if (state_ == State::SynReceived) {
    tx_sent_ns_ = now_ns;
    (void)send_seg(kSyn | kAck, iss_, {});
    return;
  }
  if (tx_ == nullptr || tx_len_ == 0) {
    return;
  }
  if (state_ != State::Established && state_ != State::CloseWait &&
      state_ != State::FinWait1) {
    return;
  }
  size_t n = tx_len_;
  size_t mss = send_mss();
  if (n > mss) {
    n = mss;
  }
  tx_sent_ns_ = now_ns;
  (void)send_seg(kPsh | kAck, tx_seq_, {tx_.get(), n});
}

void TcpSock::reset_keepalive() {
  keepalive_probes_ = 0;
  keepalive_due_ns_ = 0;
  if (keepalive_.enabled && state_ == State::Established) {
    keepalive_due_ns_ = timer.monotonic_ns() + keepalive_.idle_sec * kNsPerSec;
  }
}

void TcpSock::keepalive_due(uint64_t now_ns) {
  if (keepalive_due_ns_ == 0 || now_ns < keepalive_due_ns_) {
    return;
  }
  if (keepalive_probes_ >= keepalive_.count) {
    fail_connection(DAVEOS_ETIMEDOUT);
    return;
  }
  /* Count attempts even on a failed route/ARP lookup. Arm before sending:
   * loopback may synchronously answer and reset this very timer. */
  ++keepalive_probes_;
  keepalive_due_ns_ = now_ns + keepalive_.interval_sec * kNsPerSec;
  (void)send_seg(kAck, snd_nxt_ - 1, {});
}

void TcpSock::service_timers(uint64_t now_ns) {
  IrqSave lock;
  for (ConnSlot& slot : g_conn) {
    TcpSock* sock = slot.sock;
    if (sock == nullptr) {
      continue;
    }
    /* Never retain a socket past nested TX or probe while data is in flight. */
    if (sock->state_ == State::Established && sock->tx_len_ == 0 &&
        sock->snd_una_ == sock->snd_nxt_) {
      sock->keepalive_due(now_ns);
    } else {
      sock->retransmit_due(now_ns);
    }
  }
}

KResult<int64_t> TcpSock::write(uintptr_t user_buf, size_t len) {
  if (shut_wr_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  size_t sent = 0;
  while (sent < len) {
    size_t room = 0;
    size_t mss = 0;
    {
      IrqSave lock;
      if (state_ != State::Established && state_ != State::CloseWait) {
        if (sent > 0) {
          break;
        }
        if (so_error_ == DAVEOS_ETIMEDOUT) {
          so_error_ = 0;
          return kerr_t<int64_t>(KError::TimedOut);
        }
        return kerr_t<int64_t>(KError::Inval);
      }
      mss = send_mss();
      room = tx_len_ < kTxUnacked ? kTxUnacked - tx_len_ : 0;
    }
    if (room == 0) {
      if (sent > 0) {
        break;
      }
      IrqSave lock;
      if (tx_len_ < kTxUnacked) {
        continue;
      }
      if (tx_wait_ != nullptr || io_nonblock_now() ||
          scheduler.current == nullptr || Process::current == nullptr) {
        return kerr_t<int64_t>(KError::Again);
      }
      tx_wait_ = scheduler.current;
      tx_proc_ = Process::current;
      tx_buf_ = user_buf;
      tx_req_ = len;
      thread_arm_io_cancel(*scheduler.current, &TcpSock::cancel_wait_io, this,
                           kTcpTagTx);
      scheduler.current->state = THREAD_WAITING;
      thread_apply_sock_timeout();
      return kerr_t<int64_t>(KError::IoBlock);
    }
    size_t chunk = len - sent;
    if (chunk > mss) {
      chunk = mss;
    }
    if (chunk > room) {
      chunk = room;
    }
    uint8_t stack[DAVEOS_TCP_MSS];
    if (!UAccess::copyin(stack, user_buf + sent, chunk)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    uint32_t seq = 0;
    {
      IrqSave lock;
      if (state_ != State::Established && state_ != State::CloseWait) {
        continue;  /* Timed out or reset during copyin. */
      }
      seq = snd_nxt_;
      snd_nxt_ += static_cast<uint32_t>(chunk);
      remember_tx(seq, {stack, chunk});
    }
    if (auto st = send_seg(kPsh | kAck, seq, {stack, chunk}); !st) {
      IrqSave lock;
      /* An ACK can land during the send. Rolling back past it would reuse
       * sequence numbers the peer has already accepted. */
      if (static_cast<int32_t>(snd_una_ - seq) <= 0) {
        snd_nxt_ = seq;
        if (tx_len_ >= chunk &&
            tx_seq_ + static_cast<uint32_t>(tx_len_) ==
                seq + static_cast<uint32_t>(chunk)) {
          tx_len_ -= chunk;
        }
      }
      if (sent == 0) {
        return kerr_t<int64_t>(st.error());
      }
      break;
    }
    sent += chunk;
  }
  return static_cast<int64_t>(sent);
}

uint16_t TcpSock::poll(uint16_t events) const {
  uint16_t re = 0;
  IrqSave lock;
  if (state_ == State::Closed && peer_.port != 0) {
    re |= DAVEOS_POLLHUP;
  }
  if ((events & DAVEOS_POLLIN) != 0) {
    if (state_ == State::Listen && !accept_q_.empty()) {
      re |= DAVEOS_POLLIN;
    }
    if (rx_len_ > 0 || peer_fin_) {
      re |= DAVEOS_POLLIN;
    }
  }
  if ((events & DAVEOS_POLLOUT) != 0 &&
      (state_ == State::Established || state_ == State::CloseWait) &&
      !shut_wr_ && tx_len_ < kTxUnacked) {
    re |= DAVEOS_POLLOUT;
  }
  if (so_error_ != 0) {
    re |= DAVEOS_POLLERR | DAVEOS_POLLHUP;
    if ((events & DAVEOS_POLLIN) != 0) {
      re |= DAVEOS_POLLIN;
    }
    if ((events & DAVEOS_POLLOUT) != 0) {
      re |= DAVEOS_POLLOUT;
    }
  }
  return re;
}

void TcpSock::poll_subscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.add(&w);
}

void TcpSock::poll_unsubscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.remove(&w);
}

uint32_t TcpSock::mode() const { return VFS_S_IFSOCK | 0600; }

int Tcp::snapshot(DaveOsSockInfo* out, int max) {
  if (out == nullptr || max < 0) {
    return 0;
  }
  IrqSave lock;
  int n = 0;
  auto push = [&](TcpSock* sock) {
    if (sock == nullptr || n >= max) {
      return;
    }
    DaveOsSockInfo& row = out[n++];
    row = {};
    row.proto = DAVEOS_NETSTAT_TCP;
    row.state = static_cast<uint32_t>(sock->state());
    row.local_addr = sock->local_addr().addr;
    row.local_port = sock->local_addr().port;
    row.remote_addr = sock->peer_addr().addr;
    row.remote_port = sock->peer_addr().port;
  };
  for (ListenSlot const& s : g_listen) {
    push(s.sock);
  }
  for (ConnSlot const& s : g_conn) {
    push(s.sock);
  }
  return n;
}
