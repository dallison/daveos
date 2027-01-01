#pragma once

#include "service_protocol.h"

// Endpoint ioctl: 1 returns new CLOEXEC descriptors, 0 keeps both ends,
// EAGAIN retires the previous pair while the requested neighbor is absent.
#define DAVEOS_SERVICE_IOC_USB_PEER 0x5382u
#define DAVEOS_USB_PEER_HEADER_MAX 128u
#define DAVEOS_USB_PEER_SLOT (32768u + DAVEOS_USB_PEER_HEADER_MAX)

struct DaveosUsbPeer {
  uint32_t target;
  uint32_t check_only; // 1: EAGAIN on replacement; never install descriptors
  uint64_t local_generation;
  uint64_t remote_generation;
  struct DaveosServiceChannel rx;
  struct DaveosServiceChannel tx;
};
