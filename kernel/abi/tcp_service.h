#pragma once

#include <stdint.h>

/* NET endpoint ioctls. START takes 0 after attach, before reporting ready.
 * ROUTE takes a DaveosTcpPacket* with family and destination filled in and
 * returns the source address to use in the TCP pseudo-header. */
#define DAVEOS_SERVICE_IOC_TCP_START 0x5330u
#define DAVEOS_SERVICE_IOC_TCP_ROUTE 0x5331u
/* Synchronous reply doorbell. The argument is the request ID, not a
 * pointer. Returns 1 only if this call delivered that payload, else 0. */
#define DAVEOS_SERVICE_IOC_TCP_DELIVER 0x5332u

/* One Subspace message: this header immediately followed by a TCP segment,
 * including its TCP header. Segment length = message length - sizeof(header).
 * tx_frames: kernel -> netd. rx_frames: netd -> kernel, then ring doorbell.
 * These channels grant no NIC or DMA access. */
struct DaveosTcpPacket {
  uint32_t family; /* AF_INET (2) or AF_INET6 (10) */
  uint32_t src;    /* IPv4 in host order */
  uint32_t dst;
  uint8_t src6[16]; /* IPv6 in network byte order */
  uint8_t dst6[16];
};
