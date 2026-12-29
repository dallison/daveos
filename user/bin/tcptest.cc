/*
 * /bin/tcptest — loopback TCP smoke: connect, keepalive, write/read.
 *
 * Usage: tcptest [port]
 */
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_packet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <print>

namespace {

bool option_is(int fd, int level, int name, int expected) {
  int value = -1;
  socklen_t len = sizeof(value);
  if (getsockopt(fd, level, name, &value, &len) == 0 &&
      len == sizeof(value) && value == expected) return true;
  std::fprintf(stderr, "tcptest: fd %d option %d:%d got %d, expected %d\n",
               fd, level, name, value, expected);
  return false;
}

bool set_option(int fd, int level, int name, int value) {
  return setsockopt(fd, level, name, &value, sizeof(value)) == 0 &&
         option_is(fd, level, name, value);
}

bool check_range(int fd, int name, int initial, int maximum) {
  if (!option_is(fd, IPPROTO_TCP, name, initial) ||
      !set_option(fd, IPPROTO_TCP, name, maximum)) {
    return false;
  }
  int invalid[] = {-1, 0, maximum + 1};
  for (int value : invalid) {
    if (setsockopt(fd, IPPROTO_TCP, name, &value, sizeof(value)) != -1 ||
        errno != EINVAL || !option_is(fd, IPPROTO_TCP, name, maximum)) {
      return false;
    }
  }
  return set_option(fd, IPPROTO_TCP, name, 1);
}

uint32_t be32(uint8_t const* p) {
  return (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) |
         (uint32_t{p[2]} << 8) | p[3];
}

int64_t now_ms() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Drain capture as packets arrive: Flight's own loopback traffic can fill
 * the capture queue before the first probe. Keep watching both stream
 * sockets past the point where an unanswered probe would time out. */
bool check_idle(int afd, int cfd, int capture, uint16_t server, uint16_t client) {
  pollfd fds[] = {{afd, POLLIN, 0}, {cfd, POLLIN, 0}, {capture, POLLIN, 0}};
  uint8_t frame[54];
  bool probe = false;
  bool replied = capture < 0;
  uint32_t seq = 0;
  uint32_t ack = 0;
  const int64_t deadline = now_ms() + 2300;
  for (;;) {
    int left = static_cast<int>(deadline - now_ms());
    if (left <= 0) break;
    int ready = poll(fds, replied ? 2 : 3, left);
    if (ready < 0 && errno == EINTR) continue;
    if (ready == 0) break;
    if (ready < 0 || fds[0].revents || fds[1].revents || !(fds[2].revents & POLLIN)) {
      std::fprintf(stderr, "tcptest: unexpected events on idle sockets: %x %x %x\n",
                   fds[0].revents, fds[1].revents, fds[2].revents);
      return false;
    }
    ssize_t n = read(capture, frame, sizeof(frame));
    if (n < 0) return false;
    if (static_cast<size_t>(n) < sizeof(frame)) {
      continue;
    }
    auto ip = frame + 14;
    auto tcp = ip + 20;
    if (ip[0] != 0x45 || ip[9] != IPPROTO_TCP || ip[2] != 0 || ip[3] != 40 ||
        be32(ip + 12) != INADDR_LOOPBACK || be32(ip + 16) != INADDR_LOOPBACK ||
        tcp[13] != 0x10) {
      continue;
    }
    uint16_t src = (tcp[0] << 8) | tcp[1];
    uint16_t dst = (tcp[2] << 8) | tcp[3];
    if (src == server && dst == client) {
      seq = be32(tcp + 4);
      ack = be32(tcp + 8);
      probe = true;
    } else if (probe && src == client && dst == server &&
               be32(tcp + 4) == ack && be32(tcp + 8) == seq + 1) {
      replied = true;
    }
  }
  if (!replied) std::fprintf(stderr, "tcptest: missing %s\n", probe ? "reply" : "probe");
  return replied && option_is(afd, SOL_SOCKET, SO_ERROR, 0);
}

bool check_keepalive(int lfd, int afd, int cfd, uint16_t server, uint16_t client) {
  if (!option_is(afd, SOL_SOCKET, SO_KEEPALIVE, 1) ||
      !option_is(afd, IPPROTO_TCP, TCP_KEEPIDLE, 1) ||
      !option_is(afd, IPPROTO_TCP, TCP_KEEPINTVL, 1) ||
      !option_is(afd, IPPROTO_TCP, TCP_KEEPCNT, 1) ||
      !option_is(cfd, SOL_SOCKET, SO_KEEPALIVE, 0) ||
      !option_is(cfd, IPPROTO_TCP, TCP_KEEPIDLE, 7200) ||
      !set_option(lfd, IPPROTO_TCP, TCP_KEEPIDLE, 45) ||
      !option_is(afd, IPPROTO_TCP, TCP_KEEPIDLE, 1)) {
    return false;
  }
  int capture = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_IP));
  if (capture < 0 && errno != EPERM) {
    std::fprintf(stderr, "tcptest: capture socket errno %d\n", errno);
    return false;
  }
  bool ok = check_idle(afd, cfd, capture, server, client);
  if (capture >= 0) close(capture);
  return ok && set_option(afd, SOL_SOCKET, SO_KEEPALIVE, 0) &&
         option_is(lfd, SOL_SOCKET, SO_KEEPALIVE, 1);
}

}  // namespace

int main(int argc, char** argv) {
  uint16_t port = 7777;
  if (argc >= 2) {
    unsigned long p = 0;
    for (const char* s = argv[1]; *s; s++) {
      if (*s < '0' || *s > '9') {
        std::fprintf(stderr, "tcptest: bad port\n");
        return 1;
      }
      p = p * 10ul + static_cast<unsigned long>(*s - '0');
      if (p > 65535) {
        std::fprintf(stderr, "tcptest: bad port\n");
        return 1;
      }
    }
    port = static_cast<uint16_t>(p);
  }

  int lfd = socket(AF_INET, SOCK_STREAM, 0);
  if (lfd < 0) {
    std::fprintf(stderr, "tcptest: listen socket failed\n");
    return 1;
  }
  if (!check_range(lfd, TCP_KEEPIDLE, 7200, 32767) ||
      !check_range(lfd, TCP_KEEPINTVL, 75, 32767) ||
      !check_range(lfd, TCP_KEEPCNT, 9, 127) ||
      !option_is(lfd, SOL_SOCKET, SO_KEEPALIVE, 0) ||
      !set_option(lfd, SOL_SOCKET, SO_KEEPALIVE, 1)) {
    std::fprintf(stderr, "tcptest: keepalive options failed\n");
    close(lfd);
    return 1;
  }

  sockaddr_in local{};
  local.sin_family = AF_INET;
  local.sin_port = htons(port);
  local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(lfd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
    std::fprintf(stderr, "tcptest: bind failed\n");
    close(lfd);
    return 1;
  }
  if (listen(lfd, 1) != 0) {
    std::fprintf(stderr, "tcptest: listen failed\n");
    close(lfd);
    return 1;
  }

  int cfd = socket(AF_INET, SOCK_STREAM, 0);
  if (cfd < 0) {
    std::fprintf(stderr, "tcptest: client socket failed\n");
    close(lfd);
    return 1;
  }
  sockaddr_in dest = local;
  if (connect(cfd, reinterpret_cast<sockaddr*>(&dest), sizeof(dest)) != 0) {
    std::fprintf(stderr, "tcptest: connect failed\n");
    close(cfd);
    close(lfd);
    return 1;
  }

  sockaddr_in peer{};
  socklen_t peerlen = sizeof(peer);
  int afd = accept(lfd, reinterpret_cast<sockaddr*>(&peer), &peerlen);
  if (afd < 0) {
    std::fprintf(stderr, "tcptest: accept failed\n");
    close(cfd);
    close(lfd);
    return 1;
  }

  if (!check_keepalive(lfd, afd, cfd, port, ntohs(peer.sin_port))) {
    std::fprintf(stderr, "tcptest: keepalive inheritance or probing failed\n");
    close(afd);
    close(cfd);
    close(lfd);
    return 1;
  }

  char const* msg = "hello-tcp";
  if (write(cfd, msg, std::strlen(msg)) < 0) {
    std::fprintf(stderr, "tcptest: client write failed\n");
    return 1;
  }

  char buf[64]{};
  ssize_t n = read(afd, buf, sizeof(buf) - 1);
  if (n < 0) {
    std::fprintf(stderr, "tcptest: server read failed\n");
    return 1;
  }
  buf[n] = '\0';

  char const* reply = "ack-tcp";
  if (write(afd, reply, std::strlen(reply)) < 0) {
    std::fprintf(stderr, "tcptest: server write failed\n");
    return 1;
  }
  char rbuf[64]{};
  ssize_t rn = read(cfd, rbuf, sizeof(rbuf) - 1);
  if (rn < 0) {
    std::fprintf(stderr, "tcptest: client read failed\n");
    return 1;
  }
  rbuf[rn] = '\0';

  char addr_text[INET_ADDRSTRLEN]{};
  uint32_t host = ntohl(peer.sin_addr.s_addr);
  if (inet_atop(host, addr_text, sizeof(addr_text)) == nullptr) {
    std::snprintf(addr_text, sizeof(addr_text), "?");
  }
  std::println("tcptest: got \"{}\" from {}:{}, reply \"{}\"", buf, addr_text,
               ntohs(peer.sin_port), rbuf);

  close(afd);
  close(cfd);
  close(lfd);
  return (std::strcmp(buf, msg) == 0 && std::strcmp(rbuf, reply) == 0) ? 0 : 1;
}
