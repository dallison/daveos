#pragma once

#include "service_protocol.h"

/* NET selects the exact nic_generation from NET_LINKS, initially with
 * net_generation zero. NETNIC selects itself (initially both zero).
 * Pass both mapped generations to refresh. Returns 0 if unchanged, 1 with a replacement
 * pair of CLOEXEC channels, or EAGAIN while either service is offline.
 * Directions are relative to the caller. Each message is one Ethernet
 * frame, with no DMA headroom, device header or kernel envelope.
 * The publisher writes the channel's nonblocking eventfd after commit. */
#define DAVEOS_SERVICE_IOC_NET_PEER 0x5334u

struct DaveosNetPeer {
  uint64_t net_generation;
  uint64_t nic_generation;
  struct DaveosServiceChannel rx;
  struct DaveosServiceChannel tx;
};
