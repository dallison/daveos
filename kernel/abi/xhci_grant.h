#pragma once

#include <stdint.h>

// USB_XHCI endpoint only. Claim returns the exclusive BAR and IRQ eventfd
// (-1 on the polling-only Pi). The endpoint owns all grants until revoke.
#define DAVEOS_SERVICE_IOC_XHCI_CLAIM 0x5380u
#define DAVEOS_SERVICE_IOC_XHCI_DMA 0x5381u

struct DaveosXhciClaim {
  uint64_t bar;
  uint64_t size;
  int32_t irq_fd;   // IRQ_ACK grant index 0
  uint32_t safety;
};

struct DaveosXhciDma {
  uint32_t pages;  // 1..16 contiguous pages
  uint32_t reserved;
  uint64_t va;
  uint64_t address;
};
