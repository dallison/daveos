#pragma once

#include <cstdint>

inline constexpr int DAVEOS_AF_INET = 2;
inline constexpr size_t DAVEOS_SOCKADDR_IN_LEN = 16;

/* Host-endian IPv4 address + port (same convention as Ipv4). */
struct InetAddr {
  uint32_t addr = 0; /* INADDR_ANY = 0 */
  uint16_t port = 0; /* host-endian */
};
