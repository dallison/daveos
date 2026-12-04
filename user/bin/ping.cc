/*
 * /bin/ping — ICMP echo via DAVEOS_SYS_PING.
 *
 * Usage: ping <host> [count]
 * A numeric address is used as written. Any other name goes through
 * getaddrinfo (/etc/hosts, then the nameserver in /etc/resolv.conf).
 * An IPv4 answer is preferred so a name with an A record is reached
 * on the IPv4 guest network.
 */
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <print>

#include <davecc_daveos_syscalls.h>

bool resolve(const char* host, bool* v6, uint32_t* addr, uint8_t addr6[16]) {
  struct addrinfo hints {};
  hints.ai_family = AF_UNSPEC;
  struct addrinfo* res = nullptr;
  if (getaddrinfo(host, nullptr, &hints, &res) != 0 || res == nullptr) {
    return false;
  }
  struct addrinfo* pick = nullptr;
  for (struct addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
    if (ai->ai_family == AF_INET) {
      pick = ai;
      break;
    }
    if (pick == nullptr && ai->ai_family == AF_INET6) {
      pick = ai;
    }
  }
  if (pick == nullptr || pick->ai_addr == nullptr) {
    freeaddrinfo(res);
    return false;
  }
  if (pick->ai_family == AF_INET) {
    auto* sin = reinterpret_cast<struct sockaddr_in*>(pick->ai_addr);
    unsigned char const* b =
        reinterpret_cast<unsigned char const*>(&sin->sin_addr);
    *addr = (static_cast<uint32_t>(b[0]) << 24) |
            (static_cast<uint32_t>(b[1]) << 16) |
            (static_cast<uint32_t>(b[2]) << 8) | static_cast<uint32_t>(b[3]);
    *v6 = false;
  } else {
    auto* sin6 = reinterpret_cast<struct sockaddr_in6*>(pick->ai_addr);
    std::memcpy(addr6, &sin6->sin6_addr, 16);
    *v6 = true;
  }
  freeaddrinfo(res);
  return true;
}

int main(int argc, char** argv) {
  if (argc < 2 || std::strcmp(argv[1], "-h") == 0) {
    std::println("usage: ping <host> [count]");
    return argc < 2 ? 1 : 0;
  }
  uint8_t addr6[16]{};
  uint32_t addr = 0;
  bool v6 = false;
  if (!resolve(argv[1], &v6, &addr, addr6)) {
    std::fprintf(stderr, "ping: bad address\n");
    return 1;
  }
  int count = 4;
  if (argc >= 3) {
    count = std::atoi(argv[2]);
    if (count <= 0) {
      count = 1;
    }
  }

  int ok = 0;
  for (int i = 0; i < count; i++) {
    int rc = v6 ? daveos_ping6(addr6, 2000) : daveos_ping(addr, 2000);
    if (rc == 0) {
      std::println("ping {} ok", argv[1]);
      ok++;
    } else {
      std::println("ping {} timeout", argv[1]);
    }
  }
  std::println("{} packets transmitted, {} received", count, ok);
  return ok > 0 ? 0 : 1;
}
