/*
 * /bin/ping — ICMP echo via DAVEOS_SYS_PING.
 *
 * Usage: ping <ipv4-or-ipv6> [count]
 */
#include <arpa/inet.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <print>

#include <davecc_daveos_syscalls.h>

int main(int argc, char** argv) {
  if (argc < 2 || std::strcmp(argv[1], "-h") == 0) {
    std::println("usage: ping <address> [count]");
    return argc < 2 ? 1 : 0;
  }
  uint8_t addr6[16]{};
  uint32_t addr = 0;
  bool v6 = std::strchr(argv[1], ':') != nullptr;
  if (v6) {
    if (inet_pton(AF_INET6, argv[1], addr6) != 1) {
      std::fprintf(stderr, "ping: bad address\n");
      return 1;
    }
  } else if (inet_ptoa(argv[1], &addr) != 1) {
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
