#pragma once

#include <stdint.h>

/* Pi 4 NETNIC instance 1 owns the SDIO function, not its host controller.
 * Only the kernel can program DMA. No physical or bus addresses cross here. */
#define DAVEOS_WIFI_INSTANCE 1u
#define DAVEOS_NIC_KIND_CYW43455 3u
#define DAVEOS_SERVICE_IOC_SDIO 0x5361u
#define DAVEOS_SDIO_MAX (511u * 64u)

enum DaveosSdioOp : uint32_t {
  DAVEOS_SDIO_PROBE = 1,
  DAVEOS_SDIO_READ52,       // returns byte as the ioctl result
  DAVEOS_SDIO_WRITE52,      // value = byte
  DAVEOS_SDIO_READ53,
  DAVEOS_SDIO_WRITE53,
  DAVEOS_SDIO_ENABLE,
  DAVEOS_SDIO_BLOCK_SIZE,   // value = 64
  DAVEOS_SDIO_DMA_ENABLED,  // returns 0 or 1
  DAVEOS_SDIO_SET_DMA,      // value = 0 or 1
  DAVEOS_SDIO_RX_LEASE,     // F2 offset 0, block mode, len multiple of 64
};

struct DaveosSdio {
  uint32_t op, func, addr, value;
  uint32_t len, block;
  uint64_t data;  // userspace buffer for ordinary CMD53 only
  // RX_LEASE uses only these identifiers and len. EAGAIN means no transfer
  // was started: read into scratch instead. Never retry other failures.
  // EIO means abandon the endpoint without recycling the lease.
  uint64_t net_generation;
  uint32_t slot, offset;
};

/* NETNIC DriverIo request from the existing WLAN_JOIN syscall. */
#define DAVEOS_WIFI_JOIN 1u
struct DaveosWifiJoin {
  char ssid[33];
  char psk[64];
};
