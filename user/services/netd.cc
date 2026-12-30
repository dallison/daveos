/*
 * TCP socket service. IP (including loopback), routing and UDP stay in the
 * kernel. Socket RPCs and raw TCP segments arrive on separate Subspace
 * channels; neither side of a connection ever calls the other directly.
 */
#include "service.h"
#include "tcp_engine.h"
#include "tcp_service.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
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

void fill_addr(const Addr& a, davesvc::phaser::NetAddr* out) {
  out->set_family(a.family);
  out->set_port(a.port);
  if (a.family == netd::kInet6) {
    out->set_ipv6(std::string_view(reinterpret_cast<const char*>(a.ipv6), 16));
  } else {
    out->set_ipv4(a.ipv4);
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
  explicit NetService(Endpoint& ep) : ep_(ep), tcp_(*this) {}

  void run() {
    auto& incoming = ep_.tx_subscriber();
    bool notice = false;
    while (alive_) {
      // One write can generate a burst of MSS-sized packets. Give their
      // ACKs a turn before the next RPC, but bound work on a busy wire.
      tcp_.set_time(now_ms());
      constexpr int kBurst = 32;
      int packets = 0;
      for (; packets < kBurst && alive_; ++packets) {
        SubspaceMessage msg{};
        if (!subspace_read_message(&incoming, &msg, false)) {
          break;
        }
        input(msg);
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
      const int timeout = tcp_.service_timers();
      if (!alive_) {
        break;
      }

      // A trigger is a counter, not a message count. Always attempt both
      // reads after draining it, including when we hit a budget above.
      pollfd fds[] = {{ep_.raw_requests().poll_fd, POLLIN, 0},
                      {incoming.poll_fd, POLLIN, 0},
                      {ep_.fd(), 0, 0}};
      const bool more = req || packets == kBurst;
      if (poll(fds, 3, more ? 0 : timeout) < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      for (const pollfd& p : fds) {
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
    DaveosTcpPacket packet{};
    packet.family = peer.family;
    packet.src = local.ipv4;
    std::memcpy(packet.src6, local.ipv6, 16);
    packet.dst = peer.ipv4;
    std::memcpy(packet.dst6, peer.ipv6, 16);
    const long rc =
        syscall(SYS_ioctl, ep_.fd(),
                static_cast<long>(DAVEOS_SERVICE_IOC_TCP_ROUTE), &packet);
    if (rc < 0) {
      return static_cast<int>(rc);
    }
    if (local.any()) {
      local.ipv4 = packet.src;
      std::memcpy(local.ipv6, packet.src6, 16);
    }
    return local.any() ? -ENETUNREACH : 0;
  }

  void emit(const Addr& src, const Addr& dst, Bytes tcp) override {
    if (!alive_) {
      return;
    }
    auto& pub = ep_.rx_publisher();
    // Explicit leases never wait for a slot. Congestion is packet loss,
    // recovered by TCP, not a reason to stall all sockets on this endpoint.
    auto lease = subspace_acquire_publisher_buffer(&pub);
    if (!lease.buffer) {
      return;
    }
    DaveosTcpPacket packet{};
    packet.family = src.family;
    packet.src = src.ipv4;
    packet.dst = dst.ipv4;
    std::memcpy(packet.src6, src.ipv6, 16);
    std::memcpy(packet.dst6, dst.ipv6, 16);
    const size_t len = sizeof(packet) + tcp.size();
    if (len > lease.buffer_size) {
      (void)subspace_release_publisher_buffer(&pub, lease);
      return;
    }
    auto* buf = static_cast<uint8_t*>(lease.buffer);
    std::memcpy(buf, &packet, sizeof(packet));
    std::memcpy(buf + sizeof(packet), tcp.data(), tcp.size());
    if (subspace_publish_publisher_buffer(&pub, lease, len)) {
      alive_ = ep_.ring_doorbell();
    }
  }

  void input(const SubspaceMessage& msg) {
    DaveosTcpPacket packet{};
    if (msg.length < sizeof(packet) + netd::kTcpHdr ||
        msg.length > sizeof(packet) + 65535) {
      return;
    }
    std::memcpy(&packet, msg.buffer, sizeof(packet));
    if (packet.family != netd::kInet && packet.family != netd::kInet6) {
      return;
    }
    Addr src{}, dst{};
    src.family = dst.family = packet.family;
    src.ipv4 = packet.src;
    dst.ipv4 = packet.dst;
    std::memcpy(src.ipv6, packet.src6, 16);
    std::memcpy(dst.ipv6, packet.dst6, 16);
    const auto* data = static_cast<const uint8_t*>(msg.buffer);
    tcp_.input(src, dst, {data + sizeof(packet), msg.length - sizeof(packet)});
  }

  void ready(uint64_t id) override {
    if (alive_) {
      alive_ = ep_.object_ready(generation_, id);
    }
  }

  bool handle(const Request& req, bool& notice) {
    generation_ = req.generation();
    const uint64_t id = req.object_id();
    Socket* s = tcp_.find(id);
    switch (req.body_case()) {
      case Request::kReleaseFieldNumber:
        notice = true;
        if (s) {
          tcp_.release(*s);
        }
        return true;
      case Request::kCancelFieldNumber:
        notice = true;
        tcp_.cancel(req.cancel().request_id());
        return true;
      case Request::kSockOpenFieldNumber: {
        const auto& m = req.sock_open();
        if (m.type() != 1 || (m.protocol() && m.protocol() != 6)) {
          return ep_.reply(req, -EPROTONOSUPPORT);
        }
        return ep_.reply(req, tcp_.open(id, m.domain()));
      }
    }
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
          fill_addr(child->peer, a->mutable_peer());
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
        const bool ok = ep_.reply_tcp_data(
            req,
            [from, s](Reply& msg) {
              if (from) {
                fill_addr(s->peer,
                          msg.mutable_sock_recv_result()->mutable_src());
              }
            },
            n, [s, n](uint8_t* out) { s->copy_rx(out, n); }, delivered);
        if (delivered) {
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
          fill_addr(peer ? s->peer : s->local, msg.mutable_sock_name());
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
  uint64_t generation_ = 0;
  bool alive_ = true;
};

}  // namespace

int main() {
  Endpoint ep(daveos::service::kEndpointFd);
  if (!ep.ok() || !ep.has_nic() || ep.is_pipe()) {
    std::fprintf(stderr, "netd: missing TCP service channels\n");
    return 1;
  }
  NetService service(ep);
  const long rc = syscall(SYS_ioctl, ep.fd(),
                          static_cast<long>(DAVEOS_SERVICE_IOC_TCP_START), 0L);
  if (rc < 0) {
    std::fprintf(stderr, "netd: TCP start failed (%ld)\n", rc);
    return 1;
  }
  std::fprintf(stderr, "netd: serving IPv4 and IPv6 TCP\n");
  daveos::service::notify_ready();
  service.run();
  return 0;
}
