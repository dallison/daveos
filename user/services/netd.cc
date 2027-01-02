/*
 * Network stack. One event loop serves socket RPCs, the local link,
 * direct NIC channels and the Ethernet bridge for builtin devices.
 */
#include "network.h"
#include "service.h"
#include "tcp_engine.h"
#include "udp_engine.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <poll.h>
#include <string_view>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace {

using daveos::service::Endpoint;
using daveos::service::Reply;
using daveos::service::Request;
using netd::Addr;
using netd::Bytes;
using netd::Socket;

uint64_t now_ms() {
  timespec t{};
  clock_gettime(CLOCK_MONOTONIC, &t);
  return static_cast<uint64_t>(t.tv_sec) * 1000 + t.tv_nsec / 1000000;
}

void fill_addr(const Addr& a, davesvc::phaser::NetAddr& out) {
  out.set_family(a.family);
  out.set_port(a.port);
  if (a.family == netd::kInet6) {
    out.set_ipv6(std::string_view(reinterpret_cast<const char*>(a.ipv6), 16));
  } else {
    out.set_ipv4(a.ipv4);
  }
}

Addr read_addr(const davesvc::phaser::NetAddr& in) {
  Addr a{};
  a.family = in.family();
  a.port = static_cast<uint16_t>(in.port());
  if (a.family == netd::kInet6 && in.ipv6().size() == 16) {
    std::memcpy(a.ipv6, in.ipv6().data(), 16);
  } else if (a.family == netd::kInet) {
    a.ipv4 = in.ipv4();
  } else {
    a.family = 0;
  }
  return a;
}

class NetService final : public netd::Transport {
 public:
  explicit NetService(Endpoint& ep)
      : ep_(ep), tcp_(*this), udp_(*this), net_(ep, *this, tcp_, udp_) {}

  void run() {
    auto& incoming = ep_.tx_subscriber();
    bool notice = false;
    while (alive_) {
      // One write can generate a burst of MSS-sized packets. Give their
      // ACKs a turn before the next RPC, but bound work on a busy wire.
      const auto now = now_ms();
      tcp_.set_time(now);
      if (!net_.refresh(now) || !net_.drain()) break;
      constexpr int kBurst = 32;
      int packets = 0;
      for (; packets < kBurst && alive_; ++packets) {
        SubspaceMessage msg{};
        if (!subspace_read_message(&incoming, &msg, false)) {
          break;
        }
        net_.builtin(msg);
        (void)subspace_release_message(&incoming, &msg);
      }
      const Request* req = ep_.try_next();
      if (notice && !ep_.ring()) {
        break;  // Return slots even for one-way RPCs.
      }
      notice = false;
      if (req && !handle(*req, notice)) {
        break;
      }
      tcp_.set_time(now_ms());
      int timeout = tcp_.service_timers();
      if (!alive_ || !net_.timers(timeout)) {
        break;
      }

      // A trigger is a counter, not a message count. Always attempt both
      // reads after draining it, including when we hit a budget above.
      constexpr size_t kFixed = 3;
      pollfd fds[kFixed + DAVEOS_NETNIC_MAX] = {
          {ep_.raw_requests().poll_fd, POLLIN, 0},
          {incoming.poll_fd, POLLIN, 0},
          {ep_.fd(), 0, 0}};
      size_t count = kFixed;
      for (const auto& peer : net_.peers()) {
        if (peer.trigger() >= 0) fds[count++] = {peer.trigger(), POLLIN, 0};
      }
      const bool more = req || packets == kBurst || net_.queued();
      if (poll(fds, count, more ? 0 : timeout) < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      // Each NetPeer::receive drains its own counter.
      for (size_t i = 0; i < kFixed; ++i) {
        const auto& p = fds[i];
        if (p.revents & (POLLHUP | POLLERR | POLLNVAL)) {
          return;
        }
        if (p.revents & POLLIN) {
          uint64_t count;
          if (read(p.fd, &count, sizeof(count)) < 0 && errno != EINTR) {
            return;
          }
        }
      }
    }
  }

 private:
  int route(Addr& local, const Addr& peer) override {
    return net_.route(local, peer, {}, true, 0);
  }

  int udp_source(Addr& local, const Addr& peer, std::string_view device,
                 uint64_t ns) override {
    return net_.route(local, peer, device, false, ns);
  }

  void emit(const Addr& src, const Addr& dst, Bytes tcp) override {
    if (alive_) net_.emit(src, dst, tcp);
  }

  void ready(uint64_t id) override {
    if (alive_) {
      alive_ = ep_.object_ready(generation_, id);
    }
  }

  bool datagram(const Request& req, netd::UdpSocket& s) {
    switch (req.body_case()) {
      case Request::kSockBindFieldNumber:
      case Request::kSockConnectFieldNumber: {
        const Addr local = s.local, peer = s.peer;
        const int rc = req.body_case() == Request::kSockBindFieldNumber
            ? udp_.bind(s, read_addr(req.sock_bind().addr()))
            : udp_.connect(s, read_addr(req.sock_connect().addr()));
        if (rc) return ep_.reply(req, rc);
        bool delivered;
        const bool ok = ep_.commit_socket(req.generation(), req.request_id(),
                                          [](Reply&) {}, delivered);
        if (!delivered) {
          s.local = local;
          s.peer = peer;
        }
        return ok;
      }
      case Request::kSockSendtoFieldNumber: {
        if (req.payload_size() > ep_.payload_max()) return ep_.reply(req, -EINVAL);
        const auto& m = req.sock_sendto();
        Addr dst = m.has_dest() ? read_addr(m.dest()) : s.peer;
        netd::UdpOutput tx{};
        int rc = udp_.prepare(s, dst, {ep_.payload(), req.payload_size()}, tx);
        if (rc) return ep_.reply(req, rc);
        return net_.datagram(req, s, tx);
      }
      case Request::kReadFieldNumber:
      case Request::kSockRecvfromFieldNumber: {
        if (s.inbox.empty()) return ep_.reply(req, -EAGAIN);
        const bool from = req.body_case() == Request::kSockRecvfromFieldNumber;
        const size_t size = from ? req.sock_recvfrom().size() : req.read().size();
        const auto& d = s.inbox.front();
        const size_t n = std::min(size, d.size);
        bool delivered;
        bool ok = ep_.reply_socket_data(req, [&](Reply& msg) {
          if (from) fill_addr(d.src, *msg.mutable_sock_recv_result()->mutable_src());
        }, n, [&](uint8_t* out) {
          if (n) std::memcpy(out, d.bytes.get(), n);
        }, delivered);
        if (delivered) s.consume();  // Discard a truncated tail, never the next packet.
        return ok;
      }
      case Request::kSockGetnameFieldNumber: {
        const bool peer = req.sock_getname().peer();
        if (peer && !s.peer.port) return ep_.reply(req, -EINVAL);
        return ep_.reply(req, 0, [&](Reply& msg) {
          fill_addr(peer ? s.peer : s.local, *msg.mutable_sock_name());
        });
      }
      case Request::kSockPollFieldNumber: {
        const auto events = req.sock_poll().events();
        const auto rev = events & (POLLOUT | (s.inbox.empty() ? 0 : POLLIN));
        return ep_.reply(req, 0, [rev](Reply& msg) {
          msg.mutable_sock_poll_result()->set_revents(rev);
        });
      }
      case Request::kSockOptionFieldNumber: {
        const auto& m = req.sock_option();
        if (m.option() == 1 && !m.set()) {
          return ep_.reply(req, 0, [](Reply& msg) {
            msg.mutable_sock_option_result()->set_value(0);
          });
        }
        if (m.option() != 25 || m.device().size() >= sizeof(s.device))
          return ep_.reply(req, -EINVAL);
        if (m.set()) {
          const auto name = m.device();
          std::memset(s.device, 0, sizeof(s.device));
          if (!name.empty()) std::memcpy(s.device, name.data(), name.size());
        }
        return ep_.reply(req, 0, [&](Reply& msg) {
          msg.mutable_sock_option_result()->set_device(std::string_view(s.device));
        });
      }
      default:
        return ep_.reply(req, -EINVAL);
    }
  }

  bool handle(const Request& req, bool& notice) {
    generation_ = req.generation();
    const uint64_t id = req.object_id();
    if (req.body_case() == Request::kUdpSnapshotFieldNumber) {
      const auto& m = req.udp_snapshot();
      daveos_sockinfo rows[256];
      size_t n = udp_.snapshot(m.netns(), {rows, std::min<uint32_t>(m.limit(), 256)});
      return ep_.reply_data(req, n * sizeof(rows[0]), [&](uint8_t* out) {
        std::memcpy(out, rows, n * sizeof(rows[0]));
      });
    }
    auto* udp = udp_.find(id);
    switch (req.body_case()) {
      case Request::kDriverIoFieldNumber:
        return net_.control(req);
      case Request::kReleaseFieldNumber:
        notice = true;
        if (net_.packets.owns(id)) {
          net_.packets.release(id);
        } else if (udp) {
          udp_.release(*udp);
        } else if (auto* s = tcp_.find(id)) {
          tcp_.release(*s);
        }
        return true;
      case Request::kCancelFieldNumber:
        notice = true;
        net_.cancel(req.cancel().request_id());
        tcp_.cancel(req.cancel().request_id());
        return true;
      case Request::kSockOpenFieldNumber: {
        const auto& m = req.sock_open();
        if (m.domain() == 17 && m.type() == 3)
          return ep_.reply(req, net_.packets.open(id, m.protocol()));
        if (m.type() == 2 && (!m.protocol() || m.protocol() == netd::kIpProtoUdp))
          return ep_.reply(req, udp_.open(id, m.netns(), m.domain()));
        if (m.type() != 1 || (m.protocol() && m.protocol() != netd::kIpProtoTcp)) {
          return ep_.reply(req, -EPROTONOSUPPORT);
        }
        return ep_.reply(req, tcp_.open(id, m.domain()));
      }
    }
    if (net_.packets.owns(id)) return net_.packets.handle(ep_, req, net_.links());
    if (udp) return datagram(req, *udp);
    Socket* s = tcp_.find(id);
    if (!s) {
      return ep_.reply(req, -EBADF);
    }
    switch (req.body_case()) {
      case Request::kSockBindFieldNumber:
        return ep_.reply(req, tcp_.bind(*s, read_addr(req.sock_bind().addr())));
      case Request::kSockListenFieldNumber:
        return ep_.reply(req, tcp_.listen(*s, req.sock_listen().backlog()));
      case Request::kSockAcceptFieldNumber: {
        if (s->state != netd::State::Listen) {
          return ep_.reply(req, -EINVAL);
        }
        Socket* child = tcp_.accept(*s, req.request_id());
        if (!child) {
          return ep_.reply(req, -EAGAIN);
        }
        return ep_.reply(req, 0, [child](Reply& msg) {
          auto* a = msg.mutable_sock_accepted();
          a->set_new_object_id(child->id);
          fill_addr(child->peer, *a->mutable_peer());
        });
      }
      case Request::kSockConnectFieldNumber:
        return ep_.reply(
            req, tcp_.connect(*s, read_addr(req.sock_connect().addr())));
      case Request::kSockShutdownFieldNumber:
        return ep_.reply(req, tcp_.shutdown(*s, req.sock_shutdown().how()));
      case Request::kSockOptionFieldNumber: {
        const auto& m = req.sock_option();
        const int result = tcp_.option(*s, m.option(), m.set(), m.value());
        if (result < 0) {
          return ep_.reply(req, result);
        }
        return ep_.reply(req, 0, [result](Reply& msg) {
          msg.mutable_sock_option_result()->set_value(result);
        });
      }
      case Request::kWriteFieldNumber:
      case Request::kSockSendtoFieldNumber: {
        if (req.payload_size() > ep_.payload_max()) {
          return ep_.reply(req, -EINVAL);
        }
        const int n = tcp_.write(*s, {ep_.payload(), req.payload_size()});
        if (n < 0) {
          return ep_.reply(req, n);
        }
        return ep_.reply_written(req, static_cast<uint32_t>(n));
      }
      case Request::kReadFieldNumber:
      case Request::kSockRecvfromFieldNumber: {
        const bool from = req.body_case() == Request::kSockRecvfromFieldNumber;
        const size_t size =
            from ? req.sock_recvfrom().size() : req.read().size();
        const int n = tcp_.readable(*s, std::min(size, ep_.payload_max()));
        if (n < 0) {
          return ep_.reply(req, n);
        }
        bool delivered;
        const bool ok = ep_.reply_socket_data(
            req,
            [from, s](Reply& msg) {
              if (from) {
                fill_addr(s->peer,
                          *msg.mutable_sock_recv_result()->mutable_src());
              }
            },
            n, [s, n](uint8_t* out) { s->copy_rx({out, static_cast<size_t>(n)}); }, delivered);
        if (delivered && n) {
          tcp_.consume(*s, n);
        }
        return ok;
      }
      case Request::kSockGetnameFieldNumber: {
        const bool peer = req.sock_getname().peer();
        if (peer && !s->connected()) {
          return ep_.reply(req, -ENOTCONN);
        }
        return ep_.reply(req, 0, [s, peer](Reply& msg) {
          fill_addr(peer ? s->peer : s->local, *msg.mutable_sock_name());
        });
      }
      case Request::kSockPollFieldNumber: {
        const uint32_t rev = s->poll(req.sock_poll().events());
        return ep_.reply(req, 0, [rev](Reply& msg) {
          msg.mutable_sock_poll_result()->set_revents(rev);
        });
      }
      default:
        return ep_.reply(req, -ENOSYS);
    }
  }

  Endpoint& ep_;
  netd::Engine tcp_;
  netd::UdpEngine udp_;
  netd::Network net_;
  uint64_t generation_ = 0;
  bool alive_ = true;
};

}  // namespace

int main() {
  Endpoint ep(daveos::service::kEndpointFd);
  if (!ep.ok() || !ep.has_bridge() || ep.is_pipe()) {
    std::fprintf(stderr, "netd: missing network service channels\n");
    return 1;
  }
  auto service = std::unique_ptr<NetService>(new (std::nothrow) NetService(ep));
  if (!service) return 1;
  const long rc = syscall(SYS_ioctl, ep.fd(),
                          static_cast<long>(DAVEOS_SERVICE_IOC_NET_START), 0L);
  if (rc < 0) {
    std::fprintf(stderr, "netd: network start failed (%ld)\n", rc);
    return 1;
  }
  std::fprintf(stderr, "netd: serving IPv4 and IPv6 TCP and UDP\n");
  daveos::service::notify_ready();
  service->run();
  return 0;
}
