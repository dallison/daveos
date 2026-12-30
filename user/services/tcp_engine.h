#pragma once

/*
 * EL0 port of kernel/net/tcp.cc. One event loop owns the entire table; no
 * waiters, user pointers or interrupt context cross the service boundary.
 * Even a loopback send is asynchronous. The only way to advance RCV.NXT
 * is to receive a checksummed segment back from IP.
 */
#include "net/tcp_wire.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <poll.h>
#include <span>
#include <utility>
#include <vector>

namespace netd {

using namespace tcp_wire;
constexpr uint32_t kInet = 2, kInet6 = 10;
constexpr size_t kMss = 1460, kMss6 = 1440;
constexpr size_t kRxDefault = 65536, kRxMax = 4 * 1024 * 1024;
constexpr size_t kTxUnacked = 16384;
constexpr size_t kSocketLimit = 1024;  // Includes half-open and TIME_WAIT.
constexpr uint64_t kRtoMs = 1000;
using Bytes = std::span<const uint8_t>;

struct Addr {
  uint32_t family = kInet;
  uint32_t ipv4 = 0;
  uint8_t ipv6[16]{};
  uint16_t port = 0;

  bool any() const {
    constexpr uint8_t zero[16]{};
    return family == kInet ? ipv4 == 0 : std::memcmp(ipv6, zero, 16) == 0;
  }
  bool operator==(const Addr& b) const {
    return family == b.family && port == b.port &&
           (family == kInet ? ipv4 == b.ipv4
                            : std::memcmp(ipv6, b.ipv6, 16) == 0);
  }
  size_t mss() const { return family == kInet6 ? kMss6 : kMss; }
};

struct Transport {
  virtual int route(Addr& local, const Addr& peer) = 0;
  virtual void emit(const Addr& src, const Addr& dst, Bytes tcp) = 0;
  virtual void ready(uint64_t id) = 0;

 protected:
  ~Transport() = default;
};

inline uint16_t tcp_checksum(const Addr& src, const Addr& dst, Bytes tcp) {
  if (src.family == kInet) return tcp_wire::tcp_checksum(src.ipv4, dst.ipv4, tcp);
  uint32_t sum = kIpProtoTcp + static_cast<uint32_t>(tcp.size());
  sum = csum_add(sum, src.ipv6);
  sum = csum_add(sum, dst.ipv6);
  return csum_fold(csum_add(sum, tcp));
}

enum class State : uint8_t {
  Closed,
  Listen,
  SynSent,
  SynReceived,
  Established,
  FinWait1,
  FinWait2,
  CloseWait,
  Closing,
  LastAck,
  TimeWait
};

struct Socket {
  uint64_t id = 0;
  uint64_t accept_request = 0;
  bool released = false;
  Addr local{}, peer{};
  State state = State::Closed;

  // A child belongs to its listener from SYN until accept, including the
  // interval in the completed queue. Only accepted children have an RPC id.
  Socket* listener = nullptr;
  size_t backlog = 0;
  size_t pending = 0;
  std::vector<Socket*> accept_q;

  uint32_t iss = 0, snd_una = 0, snd_nxt = 0, rcv_nxt = 0;
  uint16_t snd_wnd = 0, peer_mss = 536;
  std::unique_ptr<uint8_t[]> tx;
  size_t tx_len = 0;  // Unacked data starts at SND.UNA, before any FIN.
  uint64_t retransmit_at = 0, expire_at = 0;
  unsigned retransmits = 0;
  struct Keepalive {
    int enabled = 0, idle = 7200, interval = 75, count = 9;
  } keep;
  uint64_t keepalive_at = 0;
  int probes = 0;

  std::unique_ptr<uint8_t[]> rx;
  size_t rx_cap = kRxDefault, rx_head = 0, rx_len = 0;
  struct OooSeg {
    uint32_t seq;
    std::vector<uint8_t> data;
    bool fin;
  };
  std::vector<OooSeg> ooo;
  bool peer_fin = false, shut_rd = false, shut_wr = false;
  int so_error = 0;

  bool opening() const {
    return state == State::SynSent || state == State::SynReceived;
  }
  bool connected() const {
    return state != State::Closed && state != State::Listen && !opening();
  }
  bool can_send() const {
    return state == State::Established || state == State::CloseWait;
  }
  size_t send_room() const {
    const size_t limit = std::min<size_t>(kTxUnacked, snd_wnd);
    return tx_len < limit ? limit - tx_len : 0;
  }
  uint16_t window() const {
    return static_cast<uint16_t>(std::min<size_t>(rx_cap - rx_len, 65535));
  }
  uint32_t poll(uint32_t events) const {
    uint32_t re = 0;
    if (so_error) {
      re |= POLLERR | POLLHUP | POLLIN | POLLOUT;
    }
    if (state == State::Closed && peer.port != 0) {
      re |= POLLHUP;
    }
    if (!accept_q.empty() || rx_len || peer_fin || shut_rd) {
      re |= POLLIN;
    }
    if (can_send() && send_room()) {
      re |= POLLOUT;
    }
    if (peer_fin && shut_wr) {
      re |= POLLHUP;
    }
    return re & (events | POLLHUP | POLLERR);
  }

  int allocate_buffers() {
    rx.reset(new (std::nothrow) uint8_t[rx_cap]);
    tx.reset(new (std::nothrow) uint8_t[kTxUnacked]);
    return rx && tx ? 0 : -ENOMEM;
  }

  void copy_rx(uint8_t* out, size_t n) const {
    const size_t first = std::min(n, rx_cap - rx_head);
    std::memcpy(out, rx.get() + rx_head, first);
    if (n > first) {
      std::memcpy(out + first, rx.get(), n - first);
    }
  }

  int resize_rx(int value) {
    const size_t cap = std::min<size_t>(std::max(value, 4096), kRxMax);
    if (cap == rx_cap) {
      return 0;
    }
    if (cap < rx_len) {
      return -EINVAL;
    }
    if (rx) {
      std::unique_ptr<uint8_t[]> next(new (std::nothrow) uint8_t[cap]);
      if (!next) {
        return -ENOMEM;
      }
      copy_rx(next.get(), rx_len);
      rx = std::move(next);
      rx_head = 0;
    }
    rx_cap = cap;
    return 0;
  }

  void push_rx(Bytes data) {
    if (!shut_rd && !data.empty()) {
      const size_t pos = (rx_head + rx_len) % rx_cap;
      const size_t first = std::min(data.size(), rx_cap - pos);
      std::memcpy(rx.get() + pos, data.data(), first);
      if (data.size() > first) {
        std::memcpy(rx.get(), data.data() + first, data.size() - first);
      }
      rx_len += data.size();
    }
    rcv_nxt += static_cast<uint32_t>(data.size());
  }
};

class Engine {
 public:
  explicit Engine(Transport& io) : io_(io) {}

  // Monotonic milliseconds. All segments and RPCs in one bounded batch
  // share a timestamp, including retransmissions generated by that batch.
  void set_time(uint64_t now) { now_ = now; }

  Socket* find(uint64_t id) {
    for (auto& s : sockets_) {
      if (!s->released && id != 0 && s->id == id) {
        return s.get();
      }
    }
    return nullptr;
  }

  int open(uint64_t id, uint32_t family) {
    if (family != kInet && family != kInet6) {
      return -EAFNOSUPPORT;
    }
    if (!id || find(id)) {
      return -EINVAL;
    }
    if (sockets_.size() >= kSocketLimit) return -ENOMEM;
    std::unique_ptr<Socket> s(new (std::nothrow) Socket());
    if (!s) {
      return -ENOMEM;
    }
    s->id = id;
    s->local.family = family;
    sockets_.push_back(std::move(s));
    return 0;
  }

  int bind(Socket& s, Addr local, uint16_t avoid = 0) {
    if (s.local.port || s.state != State::Closed ||
        local.family != s.local.family) {
      return -EINVAL;
    }
    if (local.port == 0) {
      for (unsigned n = 0; n < 16384; ++n) {
        local.port = ephemeral_++;
        if (ephemeral_ == 0) {
          ephemeral_ = 49152;
        }
        if (local.port != avoid && !port_in_use(local, true)) {
          break;
        }
        local.port = 0;
      }
      if (!local.port) {
        return -EADDRINUSE;
      }
    } else if (port_in_use(local, false)) {
      return -EADDRINUSE;
    }
    s.local = local;
    return 0;
  }

  int listen(Socket& s, uint32_t backlog) {
    if (!s.local.port || s.peer.port ||
        (s.state != State::Closed && s.state != State::Listen)) {
      return -EINVAL;
    }
    s.backlog = std::min<uint32_t>(4096, std::max<uint32_t>(1, backlog));
    s.state = State::Listen;
    return 0;
  }

  Socket* accept(Socket& s, uint64_t request) {
    if (s.accept_q.empty()) {
      return nullptr;
    }
    Socket* child = s.accept_q.front();
    s.accept_q.erase(s.accept_q.begin());
    --s.pending;
    child->listener = nullptr;
    child->id = (1ull << 63) | ++next_child_;
    child->accept_request = request;
    return child;
  }

  int connect(Socket& s, const Addr& peer) {
    if (!peer.port || s.local.family != peer.family ||
        s.state == State::Listen) {
      return -EINVAL;
    }
    if (s.opening()) {
      return -EAGAIN;
    }
    if (s.connected()) {
      return s.peer == peer ? 0 : -EISCONN;
    }
    if (s.peer.port) {
      return s.so_error ? -s.so_error : -ENOTCONN;
    }
    if (!s.local.port) {
      int rc = bind(s, s.local, peer.port);
      if (rc < 0) {
        return rc;
      }
    }
    Addr local = s.local;
    int rc = io_.route(local, peer);
    if (rc < 0) {
      return rc;
    }
    if (local == peer || connection(local, peer)) {
      return -EADDRINUSE;
    }
    if (s.allocate_buffers() < 0) {
      return -ENOMEM;
    }
    s.local = local;
    s.peer = peer;
    s.state = State::SynSent;
    start_syn(s);
    return -EAGAIN;
  }

  int option(Socket& s, uint32_t opt, bool set, int value) {
    if (opt == 1) {
      if (set) {
        return -EINVAL;
      }
      return std::exchange(s.so_error, 0);
    }
    if (opt == 2) {
      if (set) {
        const uint16_t old = s.window();
        int rc = s.resize_rx(value);
        if (rc < 0) {
          return rc;
        }
        if (s.connected() && s.window() > old) {
          send(s, kAck, s.snd_nxt);
        }
      }
      return static_cast<int>(s.rx_cap);
    }
    int* field = nullptr;
    switch (opt) {
      case 3:
        field = &s.keep.enabled;
        break;
      case 4:
        field = &s.keep.idle;
        break;
      case 5:
        field = &s.keep.interval;
        break;
      case 6:
        field = &s.keep.count;
        break;
      default:
        return -ENOPROTOOPT;
    }
    if (set) {
      if (opt == 3) {
        value = value != 0;
      } else if (value < 1 || value > (opt == 6 ? 127 : 32767)) {
        return -EINVAL;
      }
      if (*field != value) {
        *field = value;
        reset_keepalive(s);
      }
    }
    return *field;
  }

  int write(Socket& s, Bytes data) {
    if (s.shut_wr) {
      return -EPIPE;
    }
    if (s.so_error) {
      return -std::exchange(s.so_error, 0);
    }
    if (s.opening()) {
      return -EAGAIN;
    }
    if (!s.can_send()) {
      return -ENOTCONN;
    }
    if (data.empty()) {
      return 0;
    }
    if (!s.send_room()) {
      return -EAGAIN;
    }
    // Even a peer advertising an unusually small MSS cannot monopolize
    // the event loop or overrun a whole wire channel in one RPC.
    constexpr unsigned kMaxBurst = 16;
    size_t sent = 0;
    for (unsigned i = 0; i < kMaxBurst && sent < data.size() && s.send_room();
         ++i) {
      size_t n = std::min(data.size() - sent, s.send_room());
      n = std::min(n, std::min<size_t>(s.peer_mss, s.local.mss()));
      const Bytes part = data.subspan(sent, n);
      if (!s.tx_len) {
        s.retransmit_at = now_ + kRtoMs;
      }
      std::memcpy(s.tx.get() + s.tx_len, part.data(), n);
      s.tx_len += n;
      send(s, kPsh | kAck, s.snd_nxt, part);
      s.snd_nxt += static_cast<uint32_t>(n);
      sent += n;
    }
    return static_cast<int>(sent);
  }

  int readable(Socket& s, size_t limit) {
    if (!limit || s.shut_rd) {
      return 0;
    }
    if (s.rx_len) {
      return static_cast<int>(std::min(limit, s.rx_len));
    }
    if (s.so_error) {
      return -std::exchange(s.so_error, 0);
    }
    if (s.peer_fin || (s.state == State::Closed && s.peer.port)) {
      return 0;
    }
    return s.connected() || s.opening() ? -EAGAIN : -ENOTCONN;
  }

  void consume(Socket& s, size_t n) {
    const uint16_t old = s.window();
    s.rx_head = (s.rx_head + n) % s.rx_cap;
    s.rx_len -= n;
    if (!s.connected() || s.peer_fin) {
      return;
    }
    const uint32_t before = s.rcv_nxt;
    drain_ooo(s);
    if (before != s.rcv_nxt || (old < kMss && s.window() > old)) {
      send(s, kAck, s.snd_nxt);
    }
  }

  int shutdown(Socket& s, uint32_t how) {
    if (how > 2) {
      return -EINVAL;
    }
    if (!s.connected()) {
      return -ENOTCONN;
    }
    if (how != 1 && !s.shut_rd) {
      s.shut_rd = true;
      consume(s, s.rx_len);
    }
    if (how != 0 && s.can_send()) {
      s.shut_wr = true;
      s.state = s.peer_fin ? State::LastAck : State::FinWait1;
      send(s, kFin | kAck, s.snd_nxt++);
      s.retransmit_at = now_ + kRtoMs;
    }
    notify(s);
    return 0;
  }

  void cancel(uint64_t request) {
    if (!request) {
      return;
    }
    for (auto& s : sockets_) {
      if (s->accept_request == request && !s->released) {
        release(*s);
        return;
      }
    }
  }

  void release(Socket& s) {
    if (s.released) {
      return;
    }
    s.released = true;
    if (s.state == State::Listen) {
      for (auto& child : sockets_) {
        if (child->listener == &s) {
          send(*child, kRst | kAck, child->snd_nxt);
          close(*child, ECONNABORTED);
        }
      }
      close(s, 0);
    } else if (s.opening()) {
      if (s.state == State::SynReceived) {
        send(s, kRst | kAck, s.snd_nxt);
      }
      close(s, 0);
    } else if (s.connected()) {
      // A bare close is EOF, not a reset. Keep ownership through the FIN
      // exchange, so lost data and FINs can still be retransmitted.
      shutdown(s, 2);
      s.rx.reset();
      if (!s.expire_at) {
        s.expire_at = now_ + 60000;
      }
    }
  }

  void input(Addr src, Addr dst, Bytes tcp) {
    if (tcp.size() < kTcpHdr || tcp.size() > 65535 ||
        tcp_checksum(src, dst, tcp) != 0) {
      return;
    }
    const size_t doff = (tcp[12] >> 4) * 4u;
    if (doff < kTcpHdr || doff > tcp.size()) {
      return;
    }
    src.port = be16(tcp.data());
    dst.port = be16(tcp.data() + 2);
    if (!src.port || !dst.port) {
      return;
    }
    const uint32_t seq = be32(tcp.data() + 4);
    const uint32_t ack = be32(tcp.data() + 8);
    const uint8_t flags = tcp[13];
    const uint16_t window = be16(tcp.data() + 14);
    const Bytes payload = tcp.subspan(doff);
    Socket* sock = connection(dst, src);
    if (!sock) {
      if (flags & kRst) {
        return;
      }
      if ((flags & (kSyn | kAck)) == kSyn) {
        if (Socket* ln = listener(dst)) {
          passive_open(*ln, dst, src, seq, window, parse_mss(tcp, doff));
          return;
        }
      }
      // RFC 793 CLOSED: notably, refuse connects to unused local ports.
      if (flags & kAck) {
        emit(dst, src, kRst, ack, 0, 0, {});
      } else {
        const uint32_t end = seq + static_cast<uint32_t>(payload.size()) +
                             !!(flags & kSyn) + !!(flags & kFin);
        emit(dst, src, kRst | kAck, 0, end, 0, {});
      }
      return;
    }
    const uint32_t prev = sock->poll(POLLIN | POLLOUT);
    const bool opening = sock->opening();
    on_segment(*sock, seq, ack, flags, window, payload,
               flags & kSyn ? parse_mss(tcp, doff) : 0);
    if ((opening && !sock->opening()) ||
        (sock->poll(POLLIN | POLLOUT) & ~prev)) {
      notify(*sock);
    }
  }

  // Service due work even when traffic never stops. Return poll's timeout
  // for the earliest outstanding timer, or -1 on an idle table.
  int service_timers() {
    uint64_t next = 0;
    for (size_t i = 0; i < sockets_.size();) {
      Socket& s = *sockets_[i];
      if (s.expire_at && now_ >= s.expire_at) {
        close(s, 0);
      } else if (s.retransmit_at && now_ >= s.retransmit_at) {
        retransmit_due(s);
      } else if (idle(s) && now_ >= s.keepalive_at) {
        if (s.probes >= s.keep.count) {
          close(s, ETIMEDOUT);
          notify(s);
        } else {
          ++s.probes;
          s.keepalive_at = now_ + 1000ull * s.keep.interval;
          send(s, kAck, s.snd_nxt - 1);
        }
      }
      if (s.released && s.state == State::Closed) {
        if (i + 1 < sockets_.size()) {
          sockets_[i] = std::move(sockets_.back());
        }
        sockets_.pop_back();
        continue;
      }
      auto consider = [&](uint64_t at) {
        if (at && (!next || at < next)) {
          next = at;
        }
      };
      consider(s.expire_at);
      consider(s.retransmit_at);
      if (idle(s)) {
        consider(s.keepalive_at);
      }
      ++i;
    }
    if (!next) {
      return -1;
    }
    return next <= now_ ? 0 : static_cast<int>(next - now_);
  }

 private:
  Transport& io_;
  std::vector<std::unique_ptr<Socket>> sockets_;
  uint64_t now_ = 0, next_child_ = 0;
  uint32_t iss_ = 0x1000;
  uint16_t ephemeral_ = 49152;

  void notify(const Socket& s) {
    if (!s.released && s.id) {
      io_.ready(s.id);
    }
  }

  bool port_in_use(const Addr& addr, bool ephemeral) const {
    for (const auto& s : sockets_) {
      if (s->local.family != addr.family || s->local.port != addr.port) {
        continue;
      }
      if (ephemeral) {
        return true;
      }
      if (!s->released && !s->peer.port &&
          (addr.any() || s->local.any() || addr == s->local)) {
        return true;
      }
    }
    return false;
  }

  Socket* listener(const Addr& addr) {
    for (auto& s : sockets_) {
      if (s->state == State::Listen && s->local.family == addr.family &&
          s->local.port == addr.port && (s->local.any() || s->local == addr)) {
        return s.get();
      }
    }
    return nullptr;
  }

  Socket* connection(const Addr& local, const Addr& peer) {
    for (auto& s : sockets_) {
      if (s->state != State::Closed && s->state != State::Listen &&
          s->local == local && s->peer == peer) {
        return s.get();
      }
    }
    return nullptr;
  }

  void emit(const Addr& src, const Addr& dst, uint8_t flags, uint32_t seq,
            uint32_t ack, uint16_t win, Bytes payload) {
    uint8_t seg[kTcpHdr + 4 + kMss]{};
    const size_t len = tcp_wire::encode(seg, src.port, dst.port, seq, ack, flags,
                                        win, src.mss(), payload);
    if (!len) return;
    const Bytes tcp{seg, len};
    const uint16_t sum = tcp_checksum(src, dst, tcp);
    put_be16(seg + 16, sum ? sum : 0xffff);
    io_.emit(src, dst, tcp);
  }

  void send(const Socket& s, uint8_t flags, uint32_t seq, Bytes data = {}) {
    emit(s.local, s.peer, flags, seq, s.rcv_nxt, s.window(), data);
  }

  void start_syn(Socket& s) {
    s.snd_una = s.iss = iss_;
    iss_ += 0x1000;
    s.snd_nxt = s.iss + 1;
    s.retransmit_at = now_ + kRtoMs;
    send(s, s.state == State::SynSent ? kSyn : kSyn | kAck, s.iss);
  }

  void passive_open(Socket& ln, const Addr& local, const Addr& peer,
                    uint32_t seq, uint16_t win, uint16_t mss) {
    if (ln.pending >= ln.backlog || sockets_.size() >= kSocketLimit) {
      return;
    }
    std::unique_ptr<Socket> child(new (std::nothrow) Socket());
    if (!child) {
      return;
    }
    child->rx_cap = ln.rx_cap;
    if (child->allocate_buffers() < 0) {
      return;
    }
    child->listener = &ln;
    ++ln.pending;
    child->local = local;
    child->peer = peer;
    child->keep = ln.keep;
    child->rcv_nxt = seq + 1;
    child->peer_mss = mss;
    child->snd_wnd = win;
    child->state = State::SynReceived;
    start_syn(*child);
    sockets_.push_back(std::move(child));
  }

  void close(Socket& s, int error) {
    s.so_error = error;
    s.state = State::Closed;
    s.tx_len = 0;
    s.tx.reset();
    s.ooo.clear();
    s.keepalive_at = s.retransmit_at = s.expire_at = 0;
    if (s.listener) {
      auto& q = s.listener->accept_q;
      auto it = std::find(q.begin(), q.end(), &s);
      if (it != q.end()) {
        q.erase(it);
      }
      --s.listener->pending;
      s.listener = nullptr;
      s.released = true;
    }
  }

  void time_wait(Socket& s) {
    s.state = State::TimeWait;
    s.expire_at = now_ + 60000;
    s.retransmit_at = 0;
    s.tx.reset();
  }

  void reset_keepalive(Socket& s) {
    s.probes = 0;
    s.keepalive_at = s.keep.enabled && s.state == State::Established
                         ? now_ + 1000ull * s.keep.idle
                         : 0;
  }

  static bool idle(const Socket& s) {
    return s.keepalive_at && s.state == State::Established &&
           s.snd_una == s.snd_nxt;
  }

  void retransmit_due(Socket& s) {
    s.retransmit_at = now_ + kRtoMs;
    if (s.can_send() && !s.tx_len) {
      // Zero-window persist: elicit the receiver's current window.
      send(s, kAck, s.snd_nxt - 1);
      return;
    }
    if (++s.retransmits > (s.opening() ? 6u : 60u)) {
      close(s, ETIMEDOUT);
      notify(s);
      return;
    }
    if (s.opening()) {
      send(s, s.state == State::SynSent ? kSyn : kSyn | kAck, s.iss);
    } else if (s.tx_len) {
      size_t n = std::min<size_t>(s.peer_mss, s.local.mss());
      send(s, kPsh | kAck, s.snd_una, {s.tx.get(), std::min(n, s.tx_len)});
    } else {
      send(s, kFin | kAck, s.snd_nxt - 1);
    }
  }

  void forget_acked(Socket& s, uint32_t ack) {
    const size_t drop = std::min<size_t>(ack - s.snd_una, s.tx_len);
    s.tx_len -= drop;
    if (s.tx_len) {
      std::memmove(s.tx.get(), s.tx.get() + drop, s.tx_len);
    }
    s.snd_una = ack;
    s.retransmits = 0;
    s.retransmit_at = ack == s.snd_nxt ? 0 : now_ + kRtoMs;
    if (ack != s.snd_nxt) {
      return;
    }
    if (s.state == State::FinWait1) {
      s.state = State::FinWait2;
    } else if (s.state == State::Closing) {
      time_wait(s);
    } else if (s.state == State::LastAck) {
      close(s, 0);
    }
  }

  void accept_fin(Socket& s) {
    ++s.rcv_nxt;
    s.peer_fin = true;
    s.ooo.clear();
    if (s.state == State::Established) {
      s.state = State::CloseWait;
    } else if (s.state == State::FinWait1) {
      s.state = State::Closing;
    } else if (s.state == State::FinWait2) {
      time_wait(s);
    }
  }

  void drain_ooo(Socket& s) {
    // Segments overlap on retransmit. Drop only the already delivered
    // prefix; an in-order FIN still consumes one sequence number.
    for (size_t i = 0; i < s.ooo.size();) {
      const auto& part = s.ooo[i];
      if (seq_lt(s.rcv_nxt, part.seq)) {
        ++i;
        continue;
      }
      const uint32_t skip = s.rcv_nxt - part.seq;
      if (skip <= part.data.size()) {
        const Bytes data = Bytes(part.data).subspan(skip);
        const size_t n = std::min<size_t>(s.window(), data.size());
        s.push_rx(data.first(n));
        if (n < data.size()) {
          return;
        }
        if (part.fin) {
          accept_fin(s);
          return;
        }
      }
      s.ooo.erase(s.ooo.begin() + static_cast<std::ptrdiff_t>(i));
      i = 0;
    }
  }

  void receive(Socket& s, uint32_t seq, Bytes data, bool fin) {
    if (s.peer_fin) {
      return;
    }
    if (seq_lt(seq, s.rcv_nxt)) {
      const uint32_t skip = s.rcv_nxt - seq;
      if (skip > data.size()) {
        return;
      }
      data = data.subspan(skip);
      seq = s.rcv_nxt;
    }
    const size_t offset = seq - s.rcv_nxt;
    if (offset > s.window()) {
      return;
    }
    const size_t room = s.window() - offset;
    if (data.size() > room) {
      data = data.first(room);
      fin = false;
    }
    if (data.empty() && !fin) {
      return;
    }
    if (offset) {
      if (s.ooo.size() >= 48) {
        return;
      }
      for (const auto& part : s.ooo) {
        if (part.seq == seq && part.data.size() == data.size() &&
            part.fin == fin) {
          return;
        }
      }
      Socket::OooSeg part{};
      part.seq = seq;
      part.data.assign(data.begin(), data.end());
      part.fin = fin;
      s.ooo.push_back(std::move(part));
      return;
    }
    s.push_rx(data);
    if (fin) {
      accept_fin(s);
    } else {
      drain_ooo(s);
    }
  }

  void on_segment(Socket& s, uint32_t seq, uint32_t ack, uint8_t flags,
                  uint16_t window, Bytes data, uint16_t mss) {
    if (flags & kRst) {
      if (s.state == State::TimeWait) {
        return;
      }
      if (s.state == State::SynSent) {
        if (!(flags & kAck) || ack != s.snd_nxt) {
          return;
        }
      } else if (seq != s.rcv_nxt) {
        return;
      }
      close(s, s.opening() ? ECONNREFUSED : ECONNRESET);
      return;
    }
    if (s.state == State::SynSent) {
      if (!(flags & kSyn)) {
        return;
      }
      if ((flags & kAck) && ack != s.snd_nxt) {
        send(s, kRst, ack);
        return;
      }
      s.rcv_nxt = seq + 1;
      s.peer_mss = mss;
      s.snd_wnd = window;
      s.state = State::SynReceived;
    }
    if (s.state == State::SynReceived) {
      if (flags & kSyn) {
        if (seq + 1 != s.rcv_nxt) {
          return;
        }
        if (!(flags & kAck)) {
          send(s, kSyn | kAck, s.iss);
          return;
        }
        ++seq;
      }
      if (!(flags & kAck) || ack != s.snd_nxt || seq != s.rcv_nxt) {
        return;
      }
      s.state = State::Established;
      if (s.listener) {
        s.listener->accept_q.push_back(&s);
        notify(*s.listener);
      }
      if (flags & kSyn) {
        send(s, kAck, s.snd_nxt);
      }
      // The final ACK may also carry the first data or a FIN.
    } else if (flags & kSyn) {
      // A retransmitted SYN-ACK means our final handshake ACK was lost.
      send(s, kAck, s.snd_nxt);
      return;
    }
    if (!(flags & kAck)) {
      return;
    }
    if (seq_lt(s.snd_nxt, ack) || seq_lt(s.rcv_nxt + s.window(), seq) ||
        (seq_lt(seq, s.rcv_nxt) && s.rcv_nxt - seq > data.size())) {
      // Includes keepalive and persist probes at RCV.NXT - 1.
      if (seq == s.rcv_nxt - 1 && ack == s.snd_una) {
        reset_keepalive(s);
      }
      send(s, kAck, s.snd_nxt);
      return;
    }
    if (!seq_lt(ack, s.snd_una)) {
      if (ack != s.snd_una) {
        forget_acked(s, ack);
      }
      if (s.state == State::Closed) {
        return;
      }
      s.snd_wnd = window;
      // A final cumulative ACK can close the window while a writer sleeps.
      // Probe until it reopens even if the first window update gets lost.
      if (s.can_send() && !s.tx_len) {
        if (window) {
          s.retransmit_at = 0;
        } else if (!s.retransmit_at) {
          s.retransmit_at = now_ + kRtoMs;
        }
      }
      reset_keepalive(s);
    }
    if (!data.empty() || (flags & kFin)) {
      receive(s, seq, data, flags & kFin);
      send(s, kAck, s.snd_nxt);
    }
  }
};

}  // namespace netd
