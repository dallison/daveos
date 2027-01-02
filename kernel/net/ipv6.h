#pragma once

#include "kresult.h"
#include "net.h"

#include <cstddef>
#include <cstdint>
#include <span>

/*
 * IPv6 on Ethernet: neighbor discovery, ICMPv6 echo, and UDP/TCP demux.
 * Addresses at this boundary are network-order 16-byte values. The stack
 * itself uses Addr6 and Mac. A datagram bigger than the 1500-byte IPv6 MTU
 * is fragmented (including on lo) and reassembled up to 8192 bytes.
 * AF_INET6 UDP, not TCP, accepts IPv4-mapped addresses.
 */
namespace Ipv6 {

inline constexpr uint16_t kEthIpv6 = 0x86dd;

struct IfConfig {
  uint8_t addr[16]{};
  uint8_t gateway[16]{};
  uint8_t prefix_len = 0;
  bool configured = false;
  bool has_gateway = false;
};

/* Deliver one Ethernet payload (no L2 header) from a NIC or loopback. */
void input(NetDevice* dev, uint8_t const src_mac[6],
           std::span<const uint8_t> packet);

[[nodiscard]] KStatus set_ifconfig(char const* ifname, IfConfig const& cfg);
[[nodiscard]] KStatus get_ifconfig(char const* ifname, IfConfig& out);
[[nodiscard]] KStatus configure_loopback();

/* Forget a device that is about to be deleted (see Ipv4::device_removed). */
void device_removed(NetDevice* dev);

/* Upper-layer checksum (pseudo-header + |data|, checksum field zeroed). */
[[nodiscard]] uint16_t upper_checksum(uint8_t const src[16],
                                      uint8_t const dst[16], uint8_t next,
                                      std::span<const uint8_t> data);

/* Pick a local source for |dst|. Returns false when there is no route. */
[[nodiscard]] bool choose_source(uint8_t const dst[16], uint8_t (&src_out)[16]);

/*
 * Send one upper-layer packet. A missing neighbor returns Again without
 * sleeping; the caller may retry. |src| all zeros selects the source.
 */
[[nodiscard]] KStatus send(uint8_t const src[16], uint8_t const dst[16],
                           uint8_t proto, std::span<const uint8_t> payload);

/* ICMPv6 echo. kok on reply, Again on timeout. */
[[nodiscard]] KStatus ping(uint8_t const dst[16], uint32_t timeout_ms);

}  // namespace Ipv6
