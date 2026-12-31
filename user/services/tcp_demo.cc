/* Guest half of tools/test_tcp_service.py. */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

namespace {

#define CHECK(cond)                                                         \
  do {                                                                      \
    if (!(cond)) {                                                          \
      fprintf(stderr, "tcp_demo: line %d: %s (errno %d)\n", __LINE__, #cond, \
              errno);                                                       \
      exit(1);                                                              \
    }                                                                       \
  } while (0)

constexpr size_t kWireBytes = 32768 + 37;  // More than one TCP send window.
constexpr uint32_t kHost = 0x0a000202;     // SLIRP's alias for host loopback.

sockaddr_in ipv4(uint32_t address, uint16_t port) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(address);
  a.sin_port = htons(port);
  return a;
}

short wait_for(int fd, short events) {
  pollfd p{fd, events, 0};
  int remaining_ms = 3000;
  for (;;) {
    p.revents = 0;
    struct timespec start{};
    CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
    int rc = poll(&p, 1, remaining_ms);
    if (rc == 1) break;
    struct timespec end{};
    CHECK(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
    const int64_t elapsed_ms =
        (static_cast<int64_t>(end.tv_sec) - start.tv_sec) * 1000 +
        (end.tv_nsec - start.tv_nsec) / 1000000;
    if (rc == 0) {
      fprintf(stderr, "tcp_demo: poll timed out\n");
      exit(1);
    }
    // A signal unrelated to this wait (e.g. SIGCHLD from a reaped child)
    // interrupts poll; resume it with the time left instead of failing.
    CHECK(errno == EINTR);
    remaining_ms -= static_cast<int>(elapsed_ms);
    CHECK(remaining_ms > 0);
  }
  CHECK((p.revents & POLLNVAL) == 0);
  return p.revents;
}

void check_socket_error(int fd, int expected) {
  int error = -1;
  socklen_t len = sizeof(error);
  CHECK(getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) == 0);
  CHECK(len == sizeof(error));
  if (error != expected) {
    fprintf(stderr, "tcp_demo: SO_ERROR %d, expected %d\n", error, expected);
    exit(1);
  }
}

int listener(const sockaddr* addr, socklen_t size) {
  int fd = socket(addr->sa_family, SOCK_STREAM, 0);
  CHECK(fd >= 0);
  CHECK(bind(fd, addr, size) == 0);
  CHECK(listen(fd, 2) == 0);
  return fd;
}

int dial(const sockaddr* addr, socklen_t size, bool nonblock, int expected = 0) {
  int fd = socket(addr->sa_family, SOCK_STREAM | (nonblock ? SOCK_NONBLOCK : 0),
                  IPPROTO_TCP);
  CHECK(fd >= 0);
  int rc = connect(fd, addr, size);
  if (nonblock) {
    CHECK(rc == -1 && errno == EINPROGRESS);
    short events = wait_for(fd, POLLOUT);
    CHECK(events & (expected ? POLLERR : POLLOUT));
  } else {
    CHECK(rc == 0);
  }
  check_socket_error(fd, expected);
  if (expected) check_socket_error(fd, 0);  // Reading SO_ERROR clears it.
  return fd;
}

// Match the Python peer's binary pattern across arbitrary short reads/writes.
uint8_t pattern(int seed, size_t pos) {
  return static_cast<uint8_t>(seed + pos + (pos >> 8));
}

void transfer(int fd, bool sending, int seed, size_t count) {
  uint8_t buf[4096];
  size_t offset = 0;
  while (offset < count) {
    size_t n = count - offset;
    if (n > sizeof(buf)) n = sizeof(buf);
    short event = sending ? POLLOUT : POLLIN;
    CHECK(wait_for(fd, event) & event);
    if (sending) {
      for (size_t i = 0; i < n; ++i) buf[i] = pattern(seed, offset + i);
    }
    ssize_t done = sending ? write(fd, buf, n) : read(fd, buf, n);
    if (done < 0 && errno == EAGAIN) continue;
    CHECK(done > 0);
    if (!sending) {
      for (ssize_t i = 0; i < done; ++i) {
        if (buf[i] != pattern(seed, offset + i)) {
          fprintf(stderr, "tcp_demo: payload %d corrupt at %zu\n", seed, offset + i);
          exit(1);
        }
      }
    }
    offset += done;
  }
}

void wait_netd() {
  for (int i = 0; i < 200; ++i) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0) {
      close(fd);
      return;
    }
    usleep(10000);
  }
  CHECK(false && "netd did not become ready");
}

void loopback(const sockaddr* addr, socklen_t size) {
  int server = listener(addr, size);
  int client = dial(addr, size, false);
  CHECK(wait_for(server, POLLIN) & POLLIN);
  int peer = accept(server, nullptr, nullptr);
  CHECK(peer >= 0);
  transfer(client, true, 1, 1027);
  transfer(peer, false, 1, 1027);
  transfer(peer, true, 2, 513);
  transfer(client, false, 2, 513);
  CHECK(shutdown(client, SHUT_WR) == 0);
  CHECK(wait_for(peer, POLLIN) & POLLIN);
  char byte;
  CHECK(read(peer, &byte, 1) == 0);
  close(peer);
  close(client);
  close(server);
}

void loopbacks() {
  wait_netd();
  auto v4 = ipv4(INADDR_LOOPBACK, 18081);
  loopback(reinterpret_cast<sockaddr*>(&v4), sizeof(v4));
  sockaddr_in6 v6{};
  v6.sin6_family = AF_INET6;
  v6.sin6_addr.s6_addr[15] = 1;
  v6.sin6_port = htons(18082);
  loopback(reinterpret_cast<sockaddr*>(&v6), sizeof(v6));
  puts("tcp_demo: IPv4 and IPv6 loopback PASS");
}

void wire(uint16_t host_port, uint16_t refused_port) {
  // Listen before contacting the host; the outgoing data signals readiness
  // for hostfwd, which otherwise accepts even before the guest has booted.
  auto local = ipv4(INADDR_ANY, 18080);
  int server = listener(reinterpret_cast<sockaddr*>(&local), sizeof(local));
  auto host = ipv4(kHost, host_port);
  for (int i = 0; i < 2; ++i) {
    int fd = dial(reinterpret_cast<sockaddr*>(&host), sizeof(host), i != 0);
    transfer(fd, true, 10 + i, kWireBytes);
    transfer(fd, false, 20 + i, kWireBytes);
    close(fd);
  }
  CHECK(wait_for(server, POLLIN) & POLLIN);
  int peer = accept(server, nullptr, nullptr);
  CHECK(peer >= 0);
  transfer(peer, false, 30, kWireBytes);
  transfer(peer, true, 40, kWireBytes);
  transfer(peer, false, 50, 1);  // Host checked the complete reply.
  close(peer);
  close(server);

  auto refused = ipv4(kHost, refused_port);
  close(dial(reinterpret_cast<sockaddr*>(&refused), sizeof(refused), true,
             ECONNREFUSED));
  puts("tcp_demo: SLIRP, hostfwd and SO_ERROR PASS");
}

void check_dead(int fd) {
  CHECK(wait_for(fd, POLLIN) & (POLLERR | POLLHUP));
  char byte;
  CHECK(read(fd, &byte, 1) == -1 && errno == EIO);
}

void interrupt_signal(int) {}

void interrupt_read(pid_t pid, int client, int peer, bool from) {
  CHECK(write(client, "abc", 3) == 3);
  CHECK(wait_for(peer, POLLIN) & POLLIN);
  // Freeze the sole RPC consumer with data already queued. The read must
  // be cancelled before netd can publish its reply.
  struct sigaction act{};
  act.sa_handler = interrupt_signal;
  CHECK(sigaction(SIGUSR1, &act, nullptr) == 0);
  const pid_t parent = getpid();
  CHECK(kill(pid, SIGSTOP) == 0);
  const pid_t child = fork();
  if (!child) {
    usleep(100000);
    _exit(kill(parent, SIGUSR1) != 0);
  }
  char buf[3]{};
  ssize_t n = -1;
  if (child > 0) {
    n = from ? recvfrom(peer, buf, sizeof(buf), 0, nullptr, nullptr)
             : read(peer, buf, sizeof(buf));
  }
  const int error = errno;
  CHECK(kill(pid, SIGCONT) == 0);
  int status = 0;
  CHECK(child > 0 && waitpid(child, &status, 0) == child && status == 0);
  CHECK(n == -1 && error == EINTR);
  {
    const short ev = wait_for(peer, POLLIN);
    if ((ev & POLLIN) == 0) {
      fprintf(stderr, "tcp_demo: interrupt_read(from=%d) revents=0x%x\n",
              from ? 1 : 0, ev);
    }
    CHECK(ev & POLLIN);
  }
  CHECK(read(peer, buf, sizeof(buf)) == 3 && !memcmp(buf, "abc", 3));
}

void stale(pid_t pid) {
  CHECK(pid > 1);
  auto addr = ipv4(INADDR_LOOPBACK, 18083);
  int server = listener(reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
  int client = dial(reinterpret_cast<sockaddr*>(&addr), sizeof(addr), false);
  int peer = accept(server, nullptr, nullptr);
  CHECK(peer >= 0);
  interrupt_read(pid, client, peer, false);
  interrupt_read(pid, client, peer, true);
  puts("tcp_demo: interrupted read and recvfrom PASS");
  CHECK(kill(pid, SIGKILL) == 0);
  check_dead(client);
  check_dead(peer);
  wait_netd();
  // Rebind the same port while the old generation's descriptors are open.
  loopback(reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
  check_dead(client);
  check_dead(peer);
  close(peer);
  close(client);
  close(server);
  puts("tcp_demo: stale sockets across netd restart PASS");
}

void unavailable(int family) {
  CHECK(socket(family, SOCK_STREAM, 0) == -1);
  CHECK(socket(family, SOCK_STREAM, IPPROTO_TCP) == -1);
  int udp = socket(family, SOCK_DGRAM, IPPROTO_UDP);
  CHECK(udp >= 0);
  close(udp);
}

}  // namespace

int main(int argc, char** argv) {
  // Also bound blocking connect, accept and any stalled service RPC.
  alarm(8);
  if (argc == 2 && strcmp(argv[1], "loopback") == 0) {
    loopbacks();
  } else if (argc == 4 && strcmp(argv[1], "wire") == 0) {
    wire(atoi(argv[2]), atoi(argv[3]));
  } else if (argc == 3 && strcmp(argv[1], "stale") == 0) {
    stale(atoi(argv[2]));
  } else if (argc == 2 && strcmp(argv[1], "unavailable") == 0) {
    unavailable(AF_INET);
    unavailable(AF_INET6);
    puts("tcp_demo: TCP unavailable, UDP available PASS");
  } else {
    fprintf(stderr, "usage: tcp_demo loopback|wire PORT REFUSED_PORT|"
                    "stale NETD_PID|unavailable\n");
    return 2;
  }
  return 0;
}
