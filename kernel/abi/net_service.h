#pragma once

#include <stdint.h>

/* NET endpoint ioctls. START takes 0 after attach, before reporting ready. */
#define DAVEOS_SERVICE_IOC_NET_START 0x5330u
#define DAVEOS_SERVICE_IOC_NET_LINKS 0x5331u
/* Synchronous reply doorbell. The argument is the request ID, not a
 * pointer. Returns 1 only if this call delivered that payload, else 0. */
#define DAVEOS_SERVICE_IOC_NET_DELIVER 0x5332u

#define DAVEOS_SERVICE_IOC_NET_SAVE 0x5333u
#define DAVEOS_SERVICE_IOC_NET_ACCOUNT 0x5335u

/* Only builtin/module NICs need the bridge. A frame is a device cookie
 * followed by unmodified Ethernet bytes. No kernel pointers or IP headers. */
#define DAVEOS_NET_FRAME_MAX 2048u
#define DAVEOS_NET_LINK_MAX 32u
struct DaveosNetFrame {
  uint64_t cookie;
};
/* Batched sysfs accounting for frames that never enter the kernel. */
struct DaveosNetCounts {
  uint64_t cookie;
  uint64_t rx_packets, rx_bytes, tx_packets, tx_bytes;
};

/* Recoverable interface settings, NOT protocol or neighbor state. The
 * kernel exports a read-only mirror to NETIF and rtnetlink callers. */
struct DaveosNetConfig {
  uint32_t addr, mask, gateway;
  uint8_t addr6[16], gateway6[16], prefix;
  uint8_t reserved[3];
};
struct DaveosNetLink {
  uint64_t cookie;
  uint64_t nic_generation;  /* zero for builtin/module devices */
  char name[16];
  uint8_t mac[6];
  uint8_t reserved[2];
  struct DaveosNetConfig config;
};
struct DaveosNetLinks {
  uint64_t revision;
  uint32_t count;
  uint32_t ipv6;
  struct DaveosNetLink links[DAVEOS_NET_LINK_MAX];
};

/* NET DriverIo operations, payload DaveosNetLink or 4/16 address bytes. */
#define DAVEOS_NET_SET4 1u
#define DAVEOS_NET_SET6 2u
#define DAVEOS_NET_PING4 3u
#define DAVEOS_NET_PING6 4u
#define DAVEOS_NET_ADDRESS4 5u
#define DAVEOS_NET_GATEWAY4 6u

#define DAVEOS_UDP_MAX_PAYLOAD 65507u
#define DAVEOS_UDP_HEADER 8u
