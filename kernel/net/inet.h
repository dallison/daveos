#pragma once

#include "net_addr.h"

#include <cstdint>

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

inline constexpr bool ip6_is_unspec(uint8_t const a[16]) {
  return Addr6::load(a).unspec();
}

inline bool ip6_eq(uint8_t const a[16], uint8_t const b[16]) {
  return Addr6::load(a) == Addr6::load(b);
}

inline void ip6_copy(uint8_t (&dst)[16], uint8_t const src[16]) {
  Addr6::load(src).store(dst);
}

inline constexpr bool ip6_is_loopback(uint8_t const a[16]) {
  return Addr6::load(a).loopback();
}

inline constexpr bool ip6_is_linklocal(uint8_t const a[16]) {
  return Addr6::load(a).link_local();
}

inline constexpr bool ip6_is_multicast(uint8_t const a[16]) {
  return Addr6::load(a).multicast();
}

/* ::ffff:a.b.c.d. The IPv4 address is host-endian, matching Ipv4::send. */
inline constexpr bool ip6_is_v4mapped(uint8_t const a[16]) {
  return Addr6::load(a).v4_mapped();
}

inline constexpr uint32_t ip6_mapped_v4(uint8_t const a[16]) {
  return Addr6::load(a).mapped_v4();
}

inline void ip6_set_v4mapped(uint8_t (&dst)[16], uint32_t host) {
  Addr6::from_v4(host).store(dst);
}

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
