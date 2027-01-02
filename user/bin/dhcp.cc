/*
 * /sbin/dhcp — DHCPv4 client (DISCOVER/OFFER/REQUEST/ACK) for one iface.
 *
 * Usage: dhcp [--stay] [--slirp-fallback] [<ifname>]
 *   (eth0 when present, otherwise virtio-net0)
 *
 * --stay retries for a short while, then waits to be killed. FlightDirector
 * uses that so both eth0 and wlan0 can share port 68 without one exit being
 * treated as a crash, and so `flight stop` / `flight start` run them again.
 * --slirp-fallback applies the QEMU user-net address when DHCP fails.
 *
 * Applies the lease via daveos_netif(SET). Only update resolv.conf when
 * the image explicitly marks it as managed by DHCP.
 */
#include "adastra_notify.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <string_view>

#include <davecc_daveos_syscalls.h>

namespace {

constexpr uint16_t kDhcpServerPort = 67;
constexpr uint16_t kDhcpClientPort = 68;
constexpr size_t kBootpFixed = 236;
constexpr size_t kDhcpMin = kBootpFixed + 4;
constexpr size_t kDhcpMax = 548;
constexpr uint8_t kOpRequest = 1;
constexpr uint8_t kOpReply = 2;
constexpr uint8_t kHtypeEth = 1;
constexpr uint8_t kHlenEth = 6;
constexpr uint8_t kMagic0 = 99;
constexpr uint8_t kMagic1 = 130;
constexpr uint8_t kMagic2 = 83;
constexpr uint8_t kMagic3 = 99;
constexpr uint8_t kOptPad = 0;
constexpr uint8_t kOptEnd = 255;
constexpr uint8_t kOptSubnet = 1;
constexpr uint8_t kOptRouter = 3;
constexpr uint8_t kOptDns = 6;
constexpr uint8_t kOptRequestedIp = 50;
constexpr uint8_t kOptLease = 51;
constexpr uint8_t kOptMsgType = 53;
constexpr uint8_t kOptServerId = 54;
constexpr uint8_t kOptParamReq = 55;
constexpr uint8_t kDhcpDiscover = 1;
constexpr uint8_t kDhcpOffer = 2;
constexpr uint8_t kDhcpRequest = 3;
constexpr uint8_t kDhcpAck = 5;
constexpr uint8_t kDhcpNak = 6;
constexpr int kTimeoutMs = 3000;
constexpr int kRetries = 4;

std::string read_file(const std::string& path) {
  int fd = open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    return {};
  }
  char buf[128];
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) {
    return {};
  }
  while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
    n--;
  }
  buf[n] = '\0';
  return std::string(buf, static_cast<size_t>(n));
}

bool parse_mac(const std::string& s, uint8_t mac[6]) {
  unsigned a[6]{};
  if (std::sscanf(s.c_str(), "%x:%x:%x:%x:%x:%x", &a[0], &a[1], &a[2], &a[3],
                  &a[4], &a[5]) != 6) {
    return false;
  }
  for (int i = 0; i < 6; i++) {
    if (a[static_cast<size_t>(i)] > 0xffu) {
      return false;
    }
    mac[i] = static_cast<uint8_t>(a[static_cast<size_t>(i)]);
  }
  return true;
}

std::string format_ipv4(unsigned v) {
  char text[INET_ADDRSTRLEN]{};
  if (inet_atop(v, text, sizeof(text)) == nullptr) {
    return "?";
  }
  return text;
}

void update_dns(uint32_t dns) {
  constexpr const char* path = "/etc/resolv.conf";
  constexpr const char* marker = "# Managed by /sbin/dhcp";
  std::string current = read_file(path);
  if (current != marker && !current.starts_with(std::string(marker) + "\n")) {
    return;
  }
  std::string text = std::format("{}\n", marker);
  if (dns != 0) {
    text += std::format("nameserver {}\n", format_ipv4(dns));
  }
  if (text == current + "\n") {
    return;
  }
  int fd = open(path, O_WRONLY | O_TRUNC);
  if (fd < 0 ||
      write(fd, text.data(), text.size()) != static_cast<ssize_t>(text.size())) {
    std::println(stderr, "dhcp: cannot update {}", path);
  }
  if (fd >= 0) {
    close(fd);
  }
}

void put_be32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

uint32_t be32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

struct DhcpLease {
  uint32_t yiaddr = 0;
  uint32_t server = 0;
  uint32_t netmask = 0xffffff00u;
  uint32_t gateway = 0;
  uint32_t dns = 0;
  uint32_t lease_secs = 0;
  uint8_t msg_type = 0;
};

bool find_option(const uint8_t* opts, size_t len, uint8_t code, uint8_t* out,
                 size_t out_cap, size_t* out_len) {
  size_t i = 0;
  while (i < len) {
    uint8_t c = opts[i++];
    if (c == kOptPad) {
      continue;
    }
    if (c == kOptEnd) {
      break;
    }
    if (i >= len) {
      return false;
    }
    uint8_t n = opts[i++];
    if (i + n > len) {
      return false;
    }
    if (c == code) {
      size_t copy = n < out_cap ? n : out_cap;
      std::memcpy(out, opts + i, copy);
      if (out_len != nullptr) {
        *out_len = copy;
      }
      return true;
    }
    i += n;
  }
  return false;
}

bool parse_reply(const uint8_t* pkt, size_t len, uint32_t expect_xid,
                 const uint8_t mac[6], DhcpLease* out) {
  if (len < kDhcpMin || pkt[0] != kOpReply || pkt[1] != kHtypeEth) {
    return false;
  }
  if (be32(pkt + 4) != expect_xid || pkt[2] != kHlenEth ||
      std::memcmp(pkt + 28, mac, kHlenEth) != 0) {
    return false;
  }
  if (pkt[kBootpFixed] != kMagic0 || pkt[kBootpFixed + 1] != kMagic1 ||
      pkt[kBootpFixed + 2] != kMagic2 || pkt[kBootpFixed + 3] != kMagic3) {
    return false;
  }
  *out = {};
  out->yiaddr = be32(pkt + 16);
  out->server = be32(pkt + 20); /* siaddr; may be overridden by opt 54 */
  const uint8_t* opts = pkt + kBootpFixed + 4;
  size_t olen = len - (kBootpFixed + 4);
  uint8_t buf[16];
  size_t n = 0;
  if (!find_option(opts, olen, kOptMsgType, buf, sizeof(buf), &n) || n < 1) {
    return false;
  }
  out->msg_type = buf[0];
  if (find_option(opts, olen, kOptServerId, buf, sizeof(buf), &n) && n >= 4) {
    out->server = be32(buf);
  }
  if (find_option(opts, olen, kOptSubnet, buf, sizeof(buf), &n) && n >= 4) {
    out->netmask = be32(buf);
  }
  if (find_option(opts, olen, kOptRouter, buf, sizeof(buf), &n) && n >= 4) {
    out->gateway = be32(buf);
  }
  if (find_option(opts, olen, kOptDns, buf, sizeof(buf), &n) && n >= 4) {
    out->dns = be32(buf);
  }
  if (find_option(opts, olen, kOptLease, buf, sizeof(buf), &n) && n >= 4) {
    out->lease_secs = be32(buf);
  }
  return true;
}

size_t build_packet(uint8_t* pkt, size_t cap, uint8_t msg_type, uint32_t xid,
                    const uint8_t mac[6], uint32_t requested_ip,
                    uint32_t server_id) {
  if (cap < kDhcpMax) {
    return 0;
  }
  std::memset(pkt, 0, kDhcpMax);
  pkt[0] = kOpRequest;
  pkt[1] = kHtypeEth;
  pkt[2] = kHlenEth;
  put_be32(pkt + 4, xid);
  pkt[10] = 0x80;  // request broadcast replies before IPv4 is configured
  std::memcpy(pkt + 28, mac, 6);
  pkt[kBootpFixed] = kMagic0;
  pkt[kBootpFixed + 1] = kMagic1;
  pkt[kBootpFixed + 2] = kMagic2;
  pkt[kBootpFixed + 3] = kMagic3;
  size_t o = kBootpFixed + 4;
  pkt[o++] = kOptMsgType;
  pkt[o++] = 1;
  pkt[o++] = msg_type;
  pkt[o++] = kOptParamReq;
  pkt[o++] = 4;
  pkt[o++] = kOptSubnet;
  pkt[o++] = kOptRouter;
  pkt[o++] = kOptDns;
  pkt[o++] = kOptLease;
  if (requested_ip != 0) {
    pkt[o++] = kOptRequestedIp;
    pkt[o++] = 4;
    put_be32(pkt + o, requested_ip);
    o += 4;
  }
  if (server_id != 0) {
    pkt[o++] = kOptServerId;
    pkt[o++] = 4;
    put_be32(pkt + o, server_id);
    o += 4;
  }
  pkt[o++] = kOptEnd;
  return o < 300 ? 300 : o;  // zero-padded BOOTP minimum
}

int64_t now_ms() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000ll + ts.tv_nsec / 1000000;
}

bool recv_lease(int fd, uint32_t xid, const uint8_t mac[6], uint8_t want_type,
                DhcpLease* lease) {
  const int64_t deadline = now_ms() + kTimeoutMs;
  pollfd pfd{};
  pfd.fd = fd;
  pfd.events = POLLIN;
  for (;;) {
    int left = static_cast<int>(deadline - now_ms());
    if (left <= 0 || poll(&pfd, 1, left) <= 0 || !(pfd.revents & POLLIN)) {
      return false;
    }
    uint8_t buf[kDhcpMax];
    sockaddr_in src{};
    socklen_t slen = sizeof(src);
    ssize_t n = recvfrom(fd, buf, sizeof(buf), 0,
                         reinterpret_cast<sockaddr*>(&src), &slen);
    if (n < static_cast<ssize_t>(kDhcpMin)) {
      continue;
    }
    DhcpLease got{};
    if (src.sin_port != htons(kDhcpServerPort) ||
        !parse_reply(buf, static_cast<size_t>(n), xid, mac, &got)) {
      continue;
    }
    if (got.msg_type != want_type) {
      if (got.msg_type == kDhcpNak) {
        return false;
      }
      continue;
    }
    *lease = got;
    return true;
  }
}

}  // namespace

int acquire(const char* ifname) {

  std::string mac_path = std::format("/sys/class/net/{}/address", ifname);
  std::string mac_text = read_file(mac_path);
  uint8_t mac[6]{};
  if (mac_text.empty() || !parse_mac(mac_text, mac)) {
    std::println(stderr, "dhcp: {}: no such interface", ifname);
    // An optional NIC may never appear. The worker will retry offline.
    adastra_notify_ready();
    return 1;
  }

  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) {
    std::println(stderr, "dhcp: socket failed");
    return 1;
  }
  int on = 1;
  (void)setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
  (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
  /* Send and receive DHCP on this iface only. */
  if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, ifname,
                 static_cast<socklen_t>(std::strlen(ifname) + 1)) != 0) {
    std::println(stderr, "dhcp: SO_BINDTODEVICE {} failed", ifname);
    close(fd);
    return 1;
  }

  sockaddr_in local{};
  local.sin_family = AF_INET;
  local.sin_port = htons(kDhcpClientPort);
  local.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
    std::println(stderr, "dhcp: bind :{} failed", kDhcpClientPort);
    close(fd);
    return 1;
  }

  // Ready to negotiate; Flight doesn't require a reachable DHCP server.
  adastra_notify_ready();
  sockaddr_in dest{};
  dest.sin_family = AF_INET;
  dest.sin_port = htons(kDhcpServerPort);
  dest.sin_addr.s_addr = htonl(INADDR_BROADCAST);

  uint32_t xid = static_cast<uint32_t>(getpid()) ^ be32(mac + 2) ^
                 static_cast<uint32_t>(now_ms());
  DhcpLease offer{};
  bool got_offer = false;
  for (int attempt = 0; attempt < kRetries && !got_offer; attempt++) {
    uint8_t pkt[kDhcpMax];
    size_t len =
        build_packet(pkt, sizeof(pkt), kDhcpDiscover, xid, mac, 0, 0);
    if (sendto(fd, pkt, len, 0, reinterpret_cast<sockaddr*>(&dest),
               sizeof(dest)) < 0) {
      /* PHY negotiation can still be in progress at startup. */
      if (attempt + 1 < kRetries) {
        sleep(kTimeoutMs / 1000);
      }
      continue;
    }
    got_offer = recv_lease(fd, xid, mac, kDhcpOffer, &offer);
  }
  if (!got_offer || offer.yiaddr == 0) {
    std::println(stderr, "dhcp: no OFFER");
    close(fd);
    return 1;
  }

  DhcpLease ack{};
  bool got_ack = false;
  for (int attempt = 0; attempt < kRetries && !got_ack; attempt++) {
    uint8_t pkt[kDhcpMax];
    size_t len = build_packet(pkt, sizeof(pkt), kDhcpRequest, xid, mac,
                              offer.yiaddr, offer.server);
    if (sendto(fd, pkt, len, 0, reinterpret_cast<sockaddr*>(&dest),
               sizeof(dest)) < 0) {
      std::println(stderr, "dhcp: send REQUEST failed");
      close(fd);
      return 1;
    }
    got_ack = recv_lease(fd, xid, mac, kDhcpAck, &ack) &&
              ack.yiaddr == offer.yiaddr && ack.server == offer.server;
  }
  close(fd);
  if (!got_ack || ack.yiaddr == 0) {
    std::println(stderr, "dhcp: no ACK");
    return 1;
  }

  struct daveos_netif nif{};
  std::snprintf(nif.name, sizeof(nif.name), "%s", ifname);
  nif.addr = ack.yiaddr;
  nif.netmask = ack.netmask != 0 ? ack.netmask : 0xffffff00u;
  nif.gateway = ack.gateway;
  nif.flags = 1;
  if (daveos_netif(DAVEOS_NETIF_SET, &nif) != 0) {
    std::println(stderr, "dhcp: apply lease failed");
    return 1;
  }

  update_dns(ack.dns);
  std::println("{}: dhcp inet {}  netmask {}", ifname, format_ipv4(nif.addr),
               format_ipv4(nif.netmask));
  if (nif.gateway != 0) {
    std::println("        gateway {}", format_ipv4(nif.gateway));
    (void)daveos_ping(nif.gateway, 2000);
  }
  if (ack.lease_secs != 0) {
    std::println("        lease {}s  server {}", ack.lease_secs,
                 format_ipv4(ack.server));
  }
  return 0;
}

int apply_slirp_fallback(const char* ifname) {
  struct daveos_netif nif{};
  std::snprintf(nif.name, sizeof(nif.name), "%s", ifname);
  nif.addr = 0x0a00020fu;     /* 10.0.2.15 */
  nif.netmask = 0xffffff00u;  /* 255.255.255.0 */
  nif.gateway = 0x0a000202u;  /* 10.0.2.2 */
  nif.flags = 1;
  if (daveos_netif(DAVEOS_NETIF_SET, &nif) != 0) {
    std::println(stderr, "dhcp: slirp fallback failed");
    return 1;
  }
  std::println("{}: inet {}  netmask {}  gateway {}", ifname,
               format_ipv4(nif.addr), format_ipv4(nif.netmask),
               format_ipv4(nif.gateway));
  (void)daveos_ping(nif.gateway, 2000);
  return 0;
}

int main(int argc, char** argv) {
  bool stay = false;
  bool slirp_fallback = false;
  const char* ifname = nullptr;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
      std::println("usage: dhcp [--stay] [--slirp-fallback] [<ifname>]");
      return 0;
    }
    if (std::strcmp(argv[i], "--stay") == 0) {
      stay = true;
      continue;
    }
    if (std::strcmp(argv[i], "--slirp-fallback") == 0) {
      slirp_fallback = true;
      continue;
    }
    ifname = argv[i];
  }
  if (ifname == nullptr) {
    ifname = "virtio-net0";
    if (!read_file("/sys/class/net/eth0/address").empty()) {
      ifname = "eth0";
    }
  }

  /* eth0 and wlan0 both bind UDP port 68, and wlan0 is not associated yet
   * when this starts beside wifi. Retry until one of those clears, then
   * hold the process so Capcom does not treat a finished client as a crash. */
  constexpr int64_t kStayBudgetMs = 45000;
  const int64_t deadline = now_ms() + kStayBudgetMs;
  int rc = 1;
  do {
    rc = acquire(ifname);
    if (rc == 0 || !stay || now_ms() >= deadline) {
      break;
    }
    sleep(2);
  } while (true);
  if (rc != 0 && slirp_fallback) {
    rc = apply_slirp_fallback(ifname);
  }
  if (stay) {
    for (;;) {
      pause();
    }
  }
  return rc;
}
