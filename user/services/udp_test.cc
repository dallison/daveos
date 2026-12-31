/* Guest half of tools/test_udp_service.py. */
#include <arpa/inet.h>
#include <davecc_daveos_syscalls.h>
#include <errno.h>
#include <linux/if_packet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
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
      fprintf(stderr, "udp_test: line %d: %s (errno %d)\n", __LINE__, #cond, \
              errno);                                                       \
      exit(1);                                                              \
    }                                                                       \
  } while (0)

constexpr int kMax = 65507;  // DaveOS ceiling for both IP versions.
constexpr uint32_t kGuest = 0x0a00020f;    // SLIRP DHCP lease, 10.0.2.15.
constexpr uint32_t kGateway = 0x0a000202;  // SLIRP alias for host loopback.
uint8_t tx[kMax + 1], rx[kMax + 1];

template <class Addr>
sockaddr* sa(Addr& a) {
  return reinterpret_cast<sockaddr*>(&a);
}

sockaddr_in ipv4(uint32_t address, uint16_t port) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(address);
  a.sin_port = htons(port);
  return a;
}

short events(int fd) {
  pollfd p{fd, POLLIN, 0};
  CHECK(poll(&p, 1, 3000) == 1 && !(p.revents & POLLNVAL));
  return p.revents;
}

void device(int fd, const char* name) {
  socklen_t size = strlen(name) + 1;
  CHECK(setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, name, size) == 0);
  char buf[16];
  socklen_t n = sizeof(buf);
  CHECK(getsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, buf, &n) == 0);
  CHECK(n == size && !memcmp(buf, name, size));
}

template <class Addr>
void loopback(int family, Addr local) {
  int server = socket(family, SOCK_DGRAM, 0);
  int client = socket(family, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_UDP);
  CHECK(server >= 0 && client >= 0);
  CHECK(setsockopt(server, SOL_SOCKET, SO_BINDTODEVICE, "no-such-if", 11) == -1);
  device(server, "lo");
  CHECK(bind(server, sa(local), sizeof(local)) == 0);
  CHECK(bind(client, sa(local), sizeof(local)) == 0);
  Addr dest{}, source{}, from{};
  socklen_t n = sizeof(dest);
  CHECK(getsockname(server, sa(dest), &n) == 0 && n == sizeof(dest));
  CHECK(getsockname(client, sa(source), &n) == 0 && n == sizeof(source));
  CHECK(memcmp(&dest, &local, n) && memcmp(&source, &local, n));
  CHECK(read(client, rx, 1) == -1 && errno == EAGAIN);
  CHECK(recvfrom(server, rx, 1, MSG_DONTWAIT, sa(from), &n) == -1 &&
        errno == EAGAIN);

  // A short buffer discards the tail, not the following empty datagram.
  CHECK(sendto(client, "abcdef", 6, 0, sa(dest), sizeof(dest)) == 6);
  CHECK(sendto(client, "", 0, 0, sa(dest), sizeof(dest)) == 0);
  n = sizeof(from);
  CHECK(recvfrom(server, rx, 3, 0, sa(from), &n) == 3 && !memcmp(rx, "abc", 3));
  CHECK(n == sizeof(source) && !memcmp(&from, &source, n));
  CHECK(events(server) & POLLIN);
  from = {};
  CHECK(recvfrom(server, rx, 1, 0, sa(from), &n) == 0);
  CHECK(n == sizeof(source) && !memcmp(&from, &source, n));
  device(server, "");

  // sendto/recvfrom and write/read use different syscall paths. Exercise
  // the payload limit on both, with distinct patterns even on repeated runs.
  CHECK(sendto(client, tx, kMax + 1, 0, sa(dest), sizeof(dest)) == -1);
  CHECK(sendto(client, tx + 1, kMax, 0, sa(dest), sizeof(dest)) == kMax);
  CHECK(recvfrom(server, rx, sizeof(rx), 0, sa(from), &n) == kMax);
  CHECK(n == sizeof(source) && !memcmp(&from, &source, n));
  CHECK(!memcmp(rx, tx + 1, kMax));

  CHECK(connect(server, sa(source), sizeof(source)) == 0);
  CHECK(connect(client, sa(dest), sizeof(dest)) == 0);
  CHECK(getpeername(client, sa(from), &n) == 0);
  CHECK(n == sizeof(dest) && !memcmp(&from, &dest, n));
  int other = socket(family, SOCK_DGRAM, 0);
  CHECK(other >= 0);
  CHECK(sendto(other, "wrong", 5, 0, sa(dest), sizeof(dest)) == 5);
  close(other);

  // Even lo has a 1500-byte MTU. Require a single intact reassembled
  // datagram from the connected peer, not the other sender or a short write.
  CHECK(write(client, tx, kMax + 1) == -1);
  CHECK(write(client, tx, kMax) == kMax);
  CHECK(read(server, rx, sizeof(rx)) == kMax && !memcmp(rx, tx, kMax));
  CHECK(write(server, "ok", 2) == 2);
  CHECK(events(client) & POLLIN);
  CHECK(read(client, rx, 3) == 2 && !memcmp(rx, "ok", 2));
  CHECK(read(client, rx, 1) == -1 && errno == EAGAIN);
  close(client);
  close(server);
}

void mapped() {
  int server = socket(AF_INET6, SOCK_DGRAM, 0);
  int client = socket(AF_INET, SOCK_DGRAM, 0);
  CHECK(server >= 0 && client >= 0);
  sockaddr_in6 any{};
  any.sin6_family = AF_INET6;
  // Reserve the first ephemeral candidate before the IPv4 client autobinds.
  any.sin6_port = htons(49152);
  CHECK(bind(server, sa(any), sizeof(any)) == 0);
  auto dest = ipv4(INADDR_LOOPBACK, 49152);
  CHECK(sendto(client, "4", 1, 0, sa(dest), sizeof(dest)) == 1);
  CHECK(events(server) & POLLIN);
  sockaddr_in6 from{};
  socklen_t n = sizeof(from);
  CHECK(recvfrom(server, rx, 2, 0, sa(from), &n) == 1 && rx[0] == '4');
  CHECK(n == sizeof(from) && from.sin6_family == AF_INET6 && from.sin6_port);
  CHECK(from.sin6_port != any.sin6_port);
  CHECK(IN6_IS_ADDR_V4MAPPED(&from.sin6_addr));
  CHECK(!memcmp(from.sin6_addr.s6_addr + 12, &dest.sin_addr, 4));
  CHECK(sendto(server, "6", 1, 0, sa(from), n) == 1);
  sockaddr_in reply{};
  n = sizeof(reply);
  CHECK(recvfrom(client, rx, 2, 0, sa(reply), &n) == 1 && rx[0] == '6');
  CHECK(n == sizeof(dest) && !memcmp(&reply, &dest, n));
  close(client);
  close(server);
}

void wire(uint16_t port, const uint8_t* data) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  CHECK(fd >= 0);
  device(fd, "virtio-net0");
  auto local = ipv4(INADDR_ANY, 18092);
  CHECK(bind(fd, sa(local), sizeof(local)) == 0);
  // Same port but wrong ingress device: this must not precede the host reply.
  int other = socket(AF_INET, SOCK_DGRAM, 0);
  CHECK(other >= 0);
  auto lo = ipv4(INADDR_LOOPBACK, 18092);
  CHECK(sendto(other, "lo", 2, 0, sa(lo), sizeof(lo)) == 2);
  close(other);
  int capture = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_IP));
  CHECK(capture >= 0);
  auto host = ipv4(kGateway, port);
  CHECK(sendto(fd, data, 4099, 0, sa(host), sizeof(host)) == 4099);
  sockaddr_in from{};
  socklen_t n = sizeof(from);
  CHECK(recvfrom(fd, rx, 1028, 0, sa(from), &n) == 1027);
  CHECK(n == sizeof(host) && !memcmp(&from, &host, n));
  CHECK(!memcmp(rx, data + 1, 1027));
  // Read TX capture only after the peer has consumed every fragment. The
  // split header and payload must have survived as one owned frame each.
  size_t offset = 0;
  while (offset < 4099 + 8) {
    CHECK(events(capture) & POLLIN);
    const ssize_t bytes = read(capture, rx, sizeof(rx));
    CHECK(bytes > 34 && bytes <= 1514);
    if (rx[23] != IPPROTO_UDP || memcmp(rx + 30, &host.sin_addr, 4)) continue;
    CHECK(rx[14] == 0x45 && 14 + (rx[16] << 8 | rx[17]) == bytes);
    const unsigned fragment = rx[20] << 8 | rx[21];
    CHECK((fragment & 0x1fff) * 8 == offset);
    const size_t end = offset + bytes - 34;
    CHECK(end <= 4099 + 8 && bool(fragment & 0x2000) == (end < 4099 + 8));
    const size_t skip = offset ? 0 : 8;
    CHECK(end > offset + skip);
    CHECK(!memcmp(rx + 34 + skip, data + (offset + skip - 8), end - offset - skip));
    offset = end;
  }
  close(capture);
  close(fd);
  puts("udp_test: SLIRP UDP and interface filtering PASS");
}

void wait_ready() {
  for (int i = 0; i < 200; ++i) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd >= 0) {
      close(fd);
      return;
    }
    usleep(10000);
  }
  CHECK(false && "UDP did not become ready");
}

int self_connected() {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  auto a = ipv4(INADDR_LOOPBACK, 18093);
  CHECK(fd >= 0 && bind(fd, sa(a), sizeof(a)) == 0);
  CHECK(connect(fd, sa(a), sizeof(a)) == 0);
  return fd;
}

void namespaces() {
  int host = self_connected();
  daveos_sockinfo rows[16];
  int count = daveos_netstat(rows, 16);
  bool found = false;
  for (int i = 0; i < count; ++i) {
    const auto& r = rows[i];
    if (r.proto == DAVEOS_NETSTAT_UDP && r.local_port == 18093) {
      CHECK(r.local_addr == INADDR_LOOPBACK && r.remote_addr == INADDR_LOOPBACK &&
            r.remote_port == 18093 && r.state == 1);
      found = true;
    }
  }
  CHECK(found);
  pid_t child = fork();
  CHECK(child >= 0);
  if (!child) {
    CHECK(unshare(CLONE_NEWNET) == 0);
    CHECK(write(host, "x", 1) == -1 && errno == EACCES);
    int isolated = self_connected();  // Identical tuple, different namespace.
    CHECK(write(isolated, tx, 4099) == 4099);
    CHECK(read(isolated, rx, sizeof(rx)) == 4099 && !memcmp(tx, rx, 4099));
    auto remote = ipv4(0xc0000201, 53);
    CHECK(connect(isolated, sa(remote), sizeof(remote)) == -1 && errno == EACCES);
    _exit(0);
  }
  int status = 0;
  CHECK(waitpid(child, &status, 0) == child && status == 0);
  CHECK(recvfrom(host, rx, 1, MSG_DONTWAIT, nullptr, nullptr) < 0 && errno == EAGAIN);
  close(host);
}

void interrupted(int) {}

void cancel_empty(pid_t driver, int fd) {
  CHECK(sendto(fd, "", 0, 0, nullptr, 0) == 0);
  CHECK(events(fd) & POLLIN);
  struct sigaction act{};
  act.sa_handler = interrupted;
  CHECK(sigaction(SIGUSR1, &act, nullptr) == 0);
  // Stop netd with an empty datagram already queued. A cancelled RPC
  // must not consume it, and the next successful receive must consume it.
  const pid_t parent = getpid();
  CHECK(kill(driver, SIGSTOP) == 0);
  pid_t child = fork();
  if (!child) {
    usleep(100000);
    _exit(kill(parent, SIGUSR1) != 0);
  }
  ssize_t n = child > 0 ? recvfrom(fd, rx, 1, 0, nullptr, nullptr) : 0;
  int error = errno;
  CHECK(kill(driver, SIGCONT) == 0);
  int status = 0;
  CHECK(child > 0 && waitpid(child, &status, 0) == child && status == 0);
  CHECK(n == -1 && error == EINTR);
  CHECK(recvfrom(fd, rx, 1, MSG_DONTWAIT, nullptr, nullptr) == 0);
  CHECK(recvfrom(fd, rx, 1, MSG_DONTWAIT, nullptr, nullptr) < 0 && errno == EAGAIN);
}

void check_dead(int fd) {
  CHECK(events(fd) & (POLLERR | POLLHUP));
  CHECK(read(fd, rx, 1) == -1 && errno == EIO);
  CHECK(write(fd, "x", 1) == -1 && errno == EIO);
}

void stale(pid_t pid) {
  CHECK(pid > 1);
  namespaces();
  int old = self_connected();
  cancel_empty(pid, old);
  CHECK(kill(pid, SIGKILL) == 0);
  check_dead(old);
  wait_ready();
  int fresh = self_connected();  // Rebind while the stale descriptor is open.
  check_dead(old);
  close(old);
  CHECK(write(fresh, "y", 1) == 1 && read(fresh, rx, 2) == 1 && rx[0] == 'y');
  close(fresh);
  puts("udp_test: stale socket across netd restart PASS");
}

// Packet sockets expose the Ethernet bytes, not a direction flag. Match
// the ARP operation and both protocol addresses, ignoring unrelated traffic.
void expect_arp(int fd, uint8_t op, uint32_t sender, uint32_t target) {
  const uint8_t header[] = {0x08, 0x06, 0, 1, 0x08, 0, 6, 4, 0, op};
  sender = htonl(sender);
  target = htonl(target);
  for (;;) {
    CHECK(events(fd) & POLLIN);
    uint8_t frame[42];
    ssize_t n = read(fd, frame, sizeof(frame));
    CHECK(n >= 0);
    if (n != 42 || memcmp(frame + 12, header, sizeof(header)) ||
        memcmp(frame + 28, &sender, 4) || memcmp(frame + 38, &target, 4))
      continue;
    CHECK(!memcmp(frame + 6, frame + 22, 6));  // Ethernet and ARP sender.
    if (op == 1) {
      CHECK(!memcmp(frame, "\xff\xff\xff\xff\xff\xff", 6));
    } else {
      CHECK(!memcmp(frame, frame + 32, 6));  // Reply to the target MAC.
    }
    return;
  }
}

int64_t now_ms() {
  timespec ts{};
  CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
  return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void bound_source6() {
  // Both NICs can send to ff02::1. The source belongs to the second
  // registry entry, with no SO_BINDTODEVICE to select it.
  struct daveos_netif6 cfg{};
  strcpy(cfg.name, "virtio-net1");
  CHECK(daveos_netif6(DAVEOS_NETIF_GET, &cfg) == 0 && (cfg.flags & 1));
  sockaddr_in6 src{}, dst{};
  src.sin6_family = dst.sin6_family = AF_INET6;
  memcpy(src.sin6_addr.s6_addr, cfg.addr, 16);
  CHECK(inet_pton(AF_INET6, "ff02::1", &dst.sin6_addr) == 1);
  dst.sin6_port = htons(18094);
  int fd = socket(AF_INET6, SOCK_DGRAM, 0);
  CHECK(fd >= 0 && bind(fd, sa(src), sizeof(src)) == 0);
  CHECK(sendto(fd, "6", 1, 0, sa(dst), sizeof(dst)) == 1);
  close(fd);
}

void missing_neighbor(int capture, pid_t other_nic = 0) {
  constexpr uint32_t absent = 0x0a0002fe;  // Unused on-link SLIRP address.
  const int64_t start = now_ms();
  pid_t child = fork();
  CHECK(child >= 0);
  if (!child) {
    close(capture);
    _exit(daveos_ping(absent, 2000) == -1 ? 0 : 1);
  }
  // Synchronize on the actual lookup, not a sleep after fork. The round
  // trip must finish well before the child times out, even if its exit is
  // delayed by scheduling.
  expect_arp(capture, 1, kGuest, absent);
  if (other_nic) {
    CHECK(other_nic > 1 && kill(other_nic, SIGTERM) == 0);
    while (access("/sys/class/net/virtio-net1/address", F_OK) == 0) usleep(10000);
    CHECK(errno == ENOENT);
  } else {
    // Neither an identical IPv4 lease nor an IPv6 prefix change invalidates ARP.
    struct daveos_netif v4{};
    struct daveos_netif6 v6{};
    strcpy(v4.name, "virtio-net0");
    strcpy(v6.name, "virtio-net0");
    CHECK(daveos_netif(DAVEOS_NETIF_GET, &v4) == 0);
    CHECK(daveos_netif(DAVEOS_NETIF_SET, &v4) == 0);
    CHECK(daveos_netif6(DAVEOS_NETIF_GET, &v6) == 0 && v6.prefix_len == 64);
    v6.prefix_len = 65;
    CHECK(daveos_netif6(DAVEOS_NETIF_SET, &v6) == 0);
    v6.prefix_len = 64;
    CHECK(daveos_netif6(DAVEOS_NETIF_SET, &v6) == 0);
  }
  int fd = self_connected();
  CHECK(write(fd, "z", 1) == 1 && read(fd, rx, 2) == 1 && rx[0] == 'z');
  close(fd);
  int status = 0;
  CHECK(now_ms() - start < 1500);
  CHECK(waitpid(child, &status, WNOHANG) == 0);
  CHECK(waitpid(child, &status, 0) == child && status == 0);
  // Unrelated changes must not abort the pending lookup with EIO.
  CHECK(now_ms() - start >= 1900);
  puts("udp_test: loopback during unresolved ARP PASS");
}

void recover(uint16_t port) {
  // No new DHCP transaction. The replacement must have the lease but
  // resolve the gateway anew before sending the first external datagram.
  int capture = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ARP));
  CHECK(capture >= 0);
  wire(port, tx + 1);
  expect_arp(capture, 1, kGuest, kGateway);
  expect_arp(capture, 2, kGateway, kGuest);
  CHECK(daveos_ping(kGateway, 2000) == 0);
  puts("udp_test: ARP and gateway ping after netd restart PASS");
  uint8_t lo6[16]{};
  lo6[15] = 1;
  CHECK(daveos_ping(INADDR_LOOPBACK, 2000) == 0);
  CHECK(daveos_ping6(lo6, 2000) == 0);
  puts("udp_test: IPv4 and IPv6 loopback ping PASS");
  missing_neighbor(capture);
  close(capture);
}

void unavailable(int family) {
  CHECK(socket(family, SOCK_DGRAM, 0) == -1);
  CHECK(socket(family, SOCK_DGRAM, IPPROTO_UDP) == -1);
}

}  // namespace

int main(int argc, char** argv) {
  alarm(8);
  for (size_t i = 0; i < sizeof(tx); ++i) {
    tx[i] = static_cast<uint8_t>(i + (i >> 8));
  }
  if (argc == 2 && !strcmp(argv[1], "loopback")) {
    wait_ready();
    mapped();
    loopback(AF_INET, ipv4(INADDR_LOOPBACK, 0));
    sockaddr_in6 v6{};
    v6.sin6_family = AF_INET6;
    v6.sin6_addr.s6_addr[15] = 1;
    loopback(AF_INET6, v6);
    puts("udp_test: IPv4, IPv6 and mapped loopback PASS");
  } else if (argc == 3 && !strcmp(argv[1], "wire")) {
    wire(atoi(argv[2]), tx);
  } else if (argc == 3 && !strcmp(argv[1], "stale")) {
    stale(atoi(argv[2]));
  } else if (argc == 3 && !strcmp(argv[1], "recover")) {
    recover(atoi(argv[2]));
  } else if (argc == 3 && !strcmp(argv[1], "detach")) {
    bound_source6();
    int capture = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ARP));
    CHECK(capture >= 0);
    missing_neighbor(capture, atoi(argv[2]));
    close(capture);
  } else if (argc == 2 && !strcmp(argv[1], "unavailable")) {
    unavailable(AF_INET);
    unavailable(AF_INET6);
    puts("udp_test: no kernel fallback PASS");
  } else {
    fprintf(stderr, "usage: udp_test loopback|wire PORT|stale NETD_PID|recover PORT|detach DRVD_PID|unavailable\n");
    return 2;
  }
  return 0;
}
