#pragma once

#include <cstdint>
#include <cstring>

inline constexpr int DAVEOS_AF_INET = 2;
inline constexpr int DAVEOS_AF_INET6 = 10;
inline constexpr size_t DAVEOS_SOCKADDR_IN_LEN = 16;
inline constexpr size_t DAVEOS_SOCKADDR_IN6_LEN = 28;

/* Host-endian IPv4 address + port, or a network-order IPv6 address. */
struct InetAddr {
  int family = DAVEOS_AF_INET;
  uint32_t addr = 0; /* INADDR_ANY = 0. Unused for IPv6. */
  uint8_t addr6[16]{};
  uint16_t port = 0; /* host-endian */
};

inline bool ip6_is_unspec(uint8_t const a[16]) {
  for (int i = 0; i < 16; i++) {
    if (a[i] != 0) {
      return false;
    }
  }
  return true;
}

inline bool ip6_eq(uint8_t const a[16], uint8_t const b[16]) {
  return std::memcmp(a, b, 16) == 0;
}

inline void ip6_copy(uint8_t dst[16], uint8_t const src[16]) {
  std::memcpy(dst, src, 16);
}

inline bool ip6_is_loopback(uint8_t const a[16]) {
  for (int i = 0; i < 15; i++) {
    if (a[i] != 0) {
      return false;
    }
  }
  return a[15] == 1;
}

inline bool ip6_is_linklocal(uint8_t const a[16]) {
  return a[0] == 0xfe && (a[1] & 0xc0) == 0x80;
}

inline bool ip6_is_multicast(uint8_t const a[16]) { return a[0] == 0xff; }

inline bool inet_is_any(InetAddr const& a) {
  if (a.family == DAVEOS_AF_INET6) {
    return ip6_is_unspec(a.addr6);
  }
  return a.addr == 0;
}

/* Address only; the port is not compared. */
inline bool inet_eq(InetAddr const& a, InetAddr const& b) {
  if (a.family != b.family) {
    return false;
  }
  if (a.family == DAVEOS_AF_INET6) {
    return ip6_eq(a.addr6, b.addr6);
  }
  return a.addr == b.addr;
}
