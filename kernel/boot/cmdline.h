#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Kernel command line from QEMU/firmware DTB /chosen/bootargs (-append).
 * Captured early while the low identity map is still live.
 */
namespace Cmdline {

/* Copy bootargs from |dtb_pa| into a static buffer. Safe if dtb_pa==0. */
void capture(uintptr_t dtb_pa);

const char* raw();

/* DTB /chosen/rng-seed bytes captured at boot (len 0 if the DTB had none). */
const uint8_t* rng_seed(size_t* len);

/* Captured before the PMM reuses the firmware DTB. A present controller
 * can still have an all-zero address if firmware left it in the MAC. */
bool ethernet_mac(uint8_t out[6]);

/* Inbound PCIe DMA range from /scb/pcie@7d500000 dma-ranges (Pi 4). */
struct PcieDmaRange {
  uint64_t pci_addr = 0;
  uint64_t cpu_addr = 0;
  uint64_t size = 0;
};
bool pcie_dma_range(PcieDmaRange* out);

/* True if a whitespace-separated token equals |token| exactly. */
bool has(const char* token);

/*
 * For the first token of the form key=value whose key matches |key|,
 * return a pointer to value (inside the cmdline buffer). Else nullptr.
 */
const char* value(const char* key);

}  // namespace Cmdline

extern "C" void cmdline_capture(uintptr_t dtb_pa);
