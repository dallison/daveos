/*
 * Userspace AF_INET socket service (Phase D1).
 *
 * Served via `drvd net /sbin/netd`. Handles AF_INET SOCK_DGRAM (UDP) and
 * SOCK_STREAM (TCP) syscalls routed from the kernel's InetSocketProxy over
 * Subspace (or pipe).
 */
#include "service.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <unordered_map>
#include <vector>

namespace {

using daveos::service::Endpoint;
using daveos::service::Reply;
using daveos::service::Request;

constexpr int kAfInet = 2;
constexpr int kSockStream = 1;
constexpr int kSockDgram = 2;
constexpr uint16_t kPollIn = 0x0001;
constexpr uint16_t kPollOut = 0x0004;
constexpr uint16_t kPollHup = 0x0010;
constexpr uint32_t kLoopbackV4 = 0x7f000001u;

struct Addr {
  uint32_t family = kAfInet;
  uint32_t ipv4 = 0;
  uint16_t port = 0;
};

struct Dgram {
  Addr src;
  std::vector<uint8_t> data;
};

struct Sock {
  uint64_t id = 0;
  int domain = kAfInet;
  int type = kSockStream;
  bool bound = false;
  bool listening = false;
  bool connected = false;
  bool peer_closed = false;
  bool shut_wr = false;
  Addr local{};
  Addr peer{};
  uint64_t peer_id = 0;
  std::deque<Dgram> dgrams;
  std::deque<uint8_t> stream_rx;
  std::deque<uint64_t> accept_queue;
  uint64_t accept_request = 0; /* the accept that returned this socket */
};

void fill_net_addr(const Addr& a, davesvc::phaser::NetAddr* out) {
  out->set_family(a.family);
  out->set_port(a.port);
  out->set_ipv4(a.ipv4);
}

Addr read_net_addr(const davesvc::phaser::NetAddr& in) {
  Addr a{};
  a.family = in.family();
  a.port = static_cast<uint16_t>(in.port());
  a.ipv4 = in.ipv4();
  return a;
}

class NetService {
 public:
  void handle(Endpoint& ep, const Request& req) {
    const uint64_t oid = req.object_id();
    generation_ = req.generation();
    switch (req.body_case()) {
      case Request::kReleaseFieldNumber:
        on_release(ep, oid);
        return;
      case Request::kCancelFieldNumber:
        on_cancel(ep, req.cancel().request_id());
        return;
      case Request::kSockOpenFieldNumber:
        ep.reply(req, on_open(oid, req.sock_open()));
        return;
      case Request::kSockBindFieldNumber:
        ep.reply(req, on_bind(oid, read_net_addr(req.sock_bind().addr())));
        return;
      case Request::kSockListenFieldNumber:
        ep.reply(req, on_listen(oid, req.sock_listen().backlog()));
        return;
      case Request::kSockAcceptFieldNumber:
        on_accept(ep, req, oid);
        return;
      case Request::kSockConnectFieldNumber:
        on_connect(ep, req, oid, read_net_addr(req.sock_connect().addr()));
        return;
      case Request::kSockShutdownFieldNumber:
        on_shutdown(ep, req, oid, req.sock_shutdown().how());
        return;
      case Request::kWriteFieldNumber:
        on_write(ep, req, oid);
        return;
      case Request::kReadFieldNumber:
        on_read(ep, req, oid);
        return;
      case Request::kSockSendtoFieldNumber:
        on_sendto(ep, req, oid);
        return;
      case Request::kSockRecvfromFieldNumber:
        on_recvfrom(ep, req, oid);
        return;
      case Request::kSockGetnameFieldNumber:
        on_getname(ep, req, oid, req.sock_getname().peer());
        return;
      case Request::kSockPollFieldNumber:
        on_poll(ep, req, oid, req.sock_poll().events());
        return;
      default:
        ep.reply(req, -ENOSYS);
        return;
    }
  }

 private:
  uint16_t alloc_port(int type) {
    for (uint32_t i = 0; i < 16384; i++) {
      uint16_t p = next_port_++;
      if (next_port_ < 49152) {
        next_port_ = 49152;
      }
      if (!port_in_use(type, p)) {
        return p;
      }
    }
    return 0;
  }

  bool port_in_use(int type, uint16_t port) const {
    for (const auto& [_, s] : socks_) {
      if (s.type == type && s.bound && s.local.port == port &&
          (type == kSockDgram || s.listening)) {
        return true;
      }
    }
    return false;
  }

  Sock* find(uint64_t oid) {
    auto it = socks_.find(oid);
    return it == socks_.end() ? nullptr : &it->second;
  }

  void ensure_bound(Sock& s) {
    if (s.bound) {
      return;
    }
    s.local.family = static_cast<uint32_t>(s.domain);
    s.local.ipv4 = kLoopbackV4;
    s.local.port = alloc_port(s.type);
    s.bound = s.local.port != 0;
  }

  void ready(Endpoint& ep, uint64_t oid) {
    (void)ep.object_ready(generation_, oid);
  }

  /* The caller of an accept has gone. If it had been answered, nobody owns
   * the socket it was given. */
  void on_cancel(Endpoint& ep, uint64_t request_id) {
    for (const auto& [id, s] : socks_) {
      if (s.accept_request == request_id && request_id != 0) {
        on_release(ep, uint64_t{id});
        return;
      }
    }
  }

  void on_release(Endpoint& ep, uint64_t oid) {
    auto it = socks_.find(oid);
    if (it == socks_.end()) {
      return;
    }
    const uint64_t peer_id = it->second.peer_id;
    const std::deque<uint64_t> unaccepted = std::move(it->second.accept_queue);
    socks_.erase(it);
    /* Their clients would otherwise wait for a server that is not there. */
    for (uint64_t cid : unaccepted) {
      on_release(ep, cid);
    }
    if (peer_id != 0) {
      if (Sock* peer = find(peer_id); peer != nullptr) {
        peer->peer_closed = true;
        peer->peer_id = 0;
        ready(ep, peer_id);
      }
    }
  }

  int on_open(uint64_t oid, const davesvc::phaser::SockOpen& m) {
    Sock s{};
    s.id = oid;
    s.domain = static_cast<int>(m.domain());
    s.type = static_cast<int>(m.type());
    s.local.family = m.domain();
    socks_[oid] = std::move(s);
    return 0;
  }

  int on_bind(uint64_t oid, Addr addr) {
    Sock* s = find(oid);
    if (s == nullptr) {
      return -EBADF;
    }
    if (addr.port == 0) {
      addr.port = alloc_port(s->type);
      if (addr.port == 0) {
        return -EADDRINUSE;
      }
    } else if (port_in_use(s->type, addr.port)) {
      return -EADDRINUSE;
    }
    s->local = addr;
    s->bound = true;
    return 0;
  }

  int on_listen(uint64_t oid, uint32_t) {
    Sock* s = find(oid);
    if (s == nullptr || s->type != kSockStream || !s->bound) {
      return -EINVAL;
    }
    s->listening = true;
    return 0;
  }

  void on_accept(Endpoint& ep, const Request& req, uint64_t oid) {
    Sock* s = find(oid);
    if (s == nullptr || !s->listening) {
      ep.reply(req, -EINVAL);
      return;
    }
    if (s->accept_queue.empty()) {
      ep.reply(req, -EAGAIN);
      return;
    }
    const uint64_t cid = s->accept_queue.front();
    s->accept_queue.pop_front();
    Sock* child = find(cid);
    if (child == nullptr) {
      ep.reply(req, -EAGAIN);
      return;
    }
    child->accept_request = req.request_id();
    const Addr peer = child->peer;
    ep.reply(req, 0, [cid, peer](Reply& msg) {
      auto* a = msg.mutable_sock_accepted();
      a->set_new_object_id(cid);
      fill_net_addr(peer, a->mutable_peer());
    });
  }

  void on_connect(Endpoint& ep, const Request& req, uint64_t oid,
                  const Addr& addr) {
    Sock* s = find(oid);
    if (s == nullptr) {
      ep.reply(req, -EBADF);
      return;
    }
    ensure_bound(*s);
    if (s->type == kSockDgram) {
      s->peer = addr;
      s->connected = true;
      ep.reply(req, 0);
      return;
    }
    Sock* listener = nullptr;
    for (auto& [_, cand] : socks_) {
      if (cand.type == kSockStream && cand.listening &&
          cand.local.port == addr.port) {
        listener = &cand;
        break;
      }
    }
    if (listener == nullptr) {
      ep.reply(req, -ECONNREFUSED);
      return;
    }
    const uint64_t cid = (1ull << 63) | (++next_child_id_);
    Sock child{};
    child.id = cid;
    child.domain = s->domain;
    child.type = kSockStream;
    child.bound = true;
    child.connected = true;
    child.local = listener->local;
    child.peer = s->local;
    child.peer_id = s->id;

    s->peer = listener->local;
    s->connected = true;
    s->peer_id = cid;

    const uint64_t listener_id = listener->id;
    listener->accept_queue.push_back(cid);
    socks_[cid] = std::move(child);
    ep.reply(req, 0);
    ready(ep, listener_id);
    ready(ep, oid); /* now writable, for another thread polling it */
  }

  void on_shutdown(Endpoint& ep, const Request& req, uint64_t oid,
                   uint32_t how) {
    Sock* s = find(oid);
    if (s == nullptr) {
      ep.reply(req, -EBADF);
      return;
    }
    ep.reply(req, 0);
    if (how == 1 || how == 2) {
      s->shut_wr = true;
      if (s->peer_id != 0) {
        if (Sock* peer = find(s->peer_id); peer != nullptr) {
          peer->peer_closed = true;
          ready(ep, s->peer_id);
        }
      }
    }
  }

  void deliver_dgram(Endpoint& ep, const Request& req, Sock& src,
                     const Addr& dest, const uint8_t* data, size_t len) {
    ensure_bound(src);
    ep.reply_written(req, static_cast<uint32_t>(len));
    for (auto& [id, cand] : socks_) {
      if (cand.type == kSockDgram && cand.bound &&
          cand.local.port == dest.port) {
        Dgram d{};
        d.src = src.local;
        if (d.src.ipv4 == 0) {
          d.src.ipv4 = kLoopbackV4;
        }
        d.data.assign(data, data + len);
        cand.dgrams.push_back(std::move(d));
        /* Anyone waiting saw an empty queue, so one report covers the rest. */
        if (cand.dgrams.size() == 1) {
          ready(ep, id);
        }
        break;
      }
    }
  }

  void on_write(Endpoint& ep, const Request& req, uint64_t oid) {
    Sock* s = find(oid);
    if (s == nullptr) {
      ep.reply(req, -EBADF);
      return;
    }
    const uint8_t* data = ep.payload();
    const size_t len = req.payload_size();
    if (s->type == kSockDgram) {
      if (!s->connected) {
        ep.reply(req, -EDESTADDRREQ);
        return;
      }
      deliver_dgram(ep, req, *s, s->peer, data, len);
      return;
    }
    if (!s->connected) {
      ep.reply(req, -ENOTCONN);
      return;
    }
    if (s->shut_wr || s->peer_closed || s->peer_id == 0) {
      ep.reply(req, -EPIPE);
      return;
    }
    Sock* peer = find(s->peer_id);
    if (peer == nullptr) {
      ep.reply(req, -EPIPE);
      return;
    }
    const bool was_empty = peer->stream_rx.empty();
    peer->stream_rx.insert(peer->stream_rx.end(), data, data + len);
    ep.reply_written(req, static_cast<uint32_t>(len));
    if (was_empty && len != 0) {
      ready(ep, s->peer_id);
    }
  }

  void on_read(Endpoint& ep, const Request& req, uint64_t oid) {
    Sock* s = find(oid);
    if (s == nullptr) {
      ep.reply(req, -EBADF);
      return;
    }
    const size_t max = req.read().size();
    if (s->type == kSockDgram) {
      if (s->dgrams.empty()) {
        ep.reply(req, -EAGAIN);
        return;
      }
      Dgram d = std::move(s->dgrams.front());
      s->dgrams.pop_front();
      const size_t n = d.data.size() < max ? d.data.size() : max;
      ep.reply_data(req, n, [&](uint8_t* out) {
        if (n != 0) {
          memcpy(out, d.data.data(), n);
        }
      });
      return;
    }
    if (s->stream_rx.empty()) {
      if (s->peer_closed) {
        ep.reply_data(req, 0, [](uint8_t*) {});
        return;
      }
      if (!s->connected) {
        ep.reply(req, -ENOTCONN); /* nothing can ever arrive */
        return;
      }
      ep.reply(req, -EAGAIN);
      return;
    }
    const size_t n = s->stream_rx.size() < max ? s->stream_rx.size() : max;
    ep.reply_data(req, n, [&](uint8_t* out) {
      for (size_t i = 0; i < n; i++) {
        out[i] = s->stream_rx.front();
        s->stream_rx.pop_front();
      }
    });
  }

  void on_sendto(Endpoint& ep, const Request& req, uint64_t oid) {
    Sock* s = find(oid);
    if (s == nullptr) {
      ep.reply(req, -EBADF);
      return;
    }
    const auto& m = req.sock_sendto();
    Addr dest{};
    if (m.has_dest()) {
      dest = read_net_addr(m.dest());
    } else if (s->connected) {
      dest = s->peer;
    } else {
      ep.reply(req, -EDESTADDRREQ);
      return;
    }
    deliver_dgram(ep, req, *s, dest, ep.payload(), req.payload_size());
  }

  void on_recvfrom(Endpoint& ep, const Request& req, uint64_t oid) {
    Sock* s = find(oid);
    if (s == nullptr) {
      ep.reply(req, -EBADF);
      return;
    }
    if (s->dgrams.empty()) {
      ep.reply(req, -EAGAIN);
      return;
    }
    Dgram d = std::move(s->dgrams.front());
    s->dgrams.pop_front();
    const size_t max = req.sock_recvfrom().size();
    const size_t n = d.data.size() < max ? d.data.size() : max;
    const Addr src = d.src;
    ep.reply_with_data(
        req,
        [src](Reply& msg) {
          fill_net_addr(src, msg.mutable_sock_recv_result()->mutable_src());
        },
        n,
        [&](uint8_t* out) {
          if (n != 0) {
            memcpy(out, d.data.data(), n);
          }
        });
  }

  void on_getname(Endpoint& ep, const Request& req, uint64_t oid, bool peer) {
    Sock* s = find(oid);
    if (s == nullptr) {
      ep.reply(req, -EBADF);
      return;
    }
    if (peer && !s->connected) {
      ep.reply(req, -ENOTCONN);
      return;
    }
    const Addr a = peer ? s->peer : s->local;
    ep.reply(req, 0, [a](Reply& msg) {
      fill_net_addr(a, msg.mutable_sock_name());
    });
  }

  void on_poll(Endpoint& ep, const Request& req, uint64_t oid,
               uint32_t events) {
    Sock* s = find(oid);
    if (s == nullptr) {
      ep.reply(req, -EBADF);
      return;
    }
    uint32_t rev = 0;
    if (s->type == kSockDgram) {
      if (!s->dgrams.empty() && (events & kPollIn)) {
        rev |= kPollIn;
      }
      if (events & kPollOut) {
        rev |= kPollOut;
      }
    } else if (s->listening) {
      if (!s->accept_queue.empty() && (events & kPollIn)) {
        rev |= kPollIn;
      }
    } else {
      if ((!s->stream_rx.empty() || s->peer_closed) && (events & kPollIn)) {
        rev |= kPollIn;
      }
      if (s->connected && !s->shut_wr && !s->peer_closed &&
          (events & kPollOut)) {
        rev |= kPollOut;
      }
      if (s->peer_closed) {
        rev |= kPollHup;
      }
    }
    ep.reply(req, 0, [rev](Reply& msg) {
      msg.mutable_sock_poll_result()->set_revents(rev);
    });
  }

  std::unordered_map<uint64_t, Sock> socks_;
  uint16_t next_port_ = 49152;
  uint64_t next_child_id_ = 0;
  uint64_t generation_ = 0;
};

}  // namespace

int main() {
  Endpoint ep(daveos::service::kEndpointFd);
  if (!ep.ok()) {
    fprintf(stderr, "netd: attach failed\n");
    return 1;
  }
  NetService svc;
  fprintf(stderr, "netd: serving AF_INET sockets\n");
  daveos::service::notify_ready();
  while (const Request* req = ep.next()) {
    svc.handle(ep, *req);
  }
  return 0;
}
