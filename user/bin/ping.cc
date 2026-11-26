/*
 * /bin/ping — ICMP echo via DAVEOS_SYS_PING.
 *
 * Usage: ping <ipv4> [count]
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
    std::println("usage: ping <ipv4> [count]");
    return argc < 2 ? 1 : 0;
  }
  uint32_t addr = 0;
  if (inet_ptoa(argv[1], &addr) != 1) {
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
    if (daveos_ping(addr, 2000) == 0) {
      std::println("ping {} ok", argv[1]);
      ok++;
    } else {
      std::println("ping {} timeout", argv[1]);
    }
  }
  std::println("{} packets transmitted, {} received", count, ok);
  return ok > 0 ? 0 : 1;
}
