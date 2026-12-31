#pragma once

#include "kresult.h"
#include "net.h"

#include <cstddef>
#include <cstdint>
#include <span>

/*
 * Minimal IPv4 on Ethernet: ARP + ICMP echo. Addresses at this boundary
 * are host-endian uint32_t (e.g. 10.0.2.15 → 0x0a00020f). The stack itself
 * uses Addr4 and Mac and reads frames through FrameView.
 */
namespace Ipv4 {

inline constexpr uint16_t kEthIpv4 = 0x0800;
inline constexpr uint16_t kEthArp = 0x0806;

struct IfConfig {
  uint32_t addr = 0;
  uint32_t netmask = 0;
  uint32_t gateway = 0;
  bool configured = false;
};

/* Deliver one Ethernet frame from a NIC IRQ / poll path. */
void input(NetDevice* dev, std::span<const uint8_t> frame);

enum class Update { All, Address, Gateway };
[[nodiscard]] KStatus set_ifconfig(const char* ifname, IfConfig const& cfg,
                                    Update update = Update::All);
[[nodiscard]] KStatus get_ifconfig(const char* ifname, IfConfig* out);

/* Forget a device that is about to be deleted, so no iface keeps a
 * dangling NetDevice* (module unload, userspace NIC driver death). */
void device_removed(NetDevice* dev);

/* Pick a local source address for |dst|. Returns false when there is no route. */
[[nodiscard]] bool choose_source(uint32_t dst, uint32_t* src_out);

/*
 * Send an IPv4 datagram (|proto| = ICMP/UDP/…). Selects a local iface,
 * resolves ARP (or loops back), and transmits. |src_ip| of 0 picks the
 * iface address; otherwise must match a configured address.
 */
[[nodiscard]] KStatus send(uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
                           std::span<const uint8_t> payload,
                           uint32_t timeout_ms = 1000,
                           char const* oif = nullptr);

/*
 * Send ICMP echo request and wait up to |timeout_ms| for a matching reply.
 * Returns kok() on reply; Again on timeout; other errors on setup failure.
 */
[[nodiscard]] KStatus ping(uint32_t dst, uint32_t timeout_ms);

}  // namespace Ipv4
