#pragma once

/*
 * PCI config space through the board's ECAM window, and a bus-0 scan that
 * finds one device by class code. Enough for the USB host controller:
 * enable it, assign its memory BARs from the board window (firmware does not
 * run), and map its INTx pin to an interrupt.
 *
 * The object owns the allocation cursor for the 32-bit MMIO window, so BARs
 * are assigned through the single global instance |pci|.
 */

#include "board.h"

#include <stddef.h>
#include <stdint.h>

class Pci {
 public:
  struct Dev {
    uint8_t bus = 0;
    uint8_t dev = 0;
    uint8_t fn = 0;
    uint16_t vendor = 0;
    uint16_t device = 0;
    uint8_t prog_if = 0;
    uint8_t sub = 0;
    uint8_t cls = 0;
    uint8_t irq_pin = 0; /* 1..4 = INTA..INTD, 0 = none */
    [[nodiscard]] uint16_t requester() const {
      return (bus << 8) | (dev << 3) | fn;
    }
  };

  /* First function on bus 0 with this class / subclass / prog-if. */
  [[nodiscard]] bool find_class(uint8_t cls, uint8_t sub, uint8_t prog_if,
                                Dev* out) const;

  /*
   * Memory BAR |index| (the BAR slot, 0..5). A 64-bit BAR uses slots index and
   * index+1. If firmware left it unassigned, an address is taken from the
   * board's 32-bit window. Returns the physical base and size.
   */
  [[nodiscard]] bool memory_bar(const Dev& d, unsigned index, uint64_t* phys,
                                uint64_t* size);

  // Disable decoding for BAR sizing, then allow MMIO for a kernel reset.
  // Neither step authorizes bus mastering.
  [[nodiscard]] bool set_memory_only(const Dev& d, bool enable) const;

  /* Attach the requester before granting bus master. A failed detach
   * means all pages exposed to the device must remain quarantined. */
  [[nodiscard]] bool enable_memory_and_bus_master(const Dev& d) const;
  [[nodiscard]] bool disable_bus_master(const Dev& d) const;

  /* interrupt ID for this device's INTx line (0 if the device has no pin). */
  [[nodiscard]] unsigned intx_irq(const Dev& d) const;

  /*
   * Pi 4: ask the VideoCore firmware to reload VL805 xHCI firmware after the
   * root complex reset. No-op on other boards and for any other device.
   */
  bool load_vl805_firmware(const Dev& d) const;

  /*
   * Offset added to CPU physical addresses to form a PCIe inbound DMA address
   * (pci_addr - cpu_addr from DTB dma-ranges; 0 on QEMU).
   */
  [[nodiscard]] uint64_t dma_offset() const;

  /*
   * Text listing of every function on bus 0 for /proc/pci, one line each:
   *   BB:DD.F VVVV DDDD CC SS PP PIN IRQ BAR0 .. BAR5
   * Hex throughout. PIN is the INTx pin (0 = none) and IRQ the interrupt ID (0 =
   * none). BARs are the raw config words, so listing never writes to a device.
   * Returns the bytes written, not counting the NUL.
   */
  [[nodiscard]] size_t format_devices(char* buf, size_t buflen) const;

 private:
  [[nodiscard]] volatile uint8_t* config_addr(const Dev& d, uint16_t off) const;
  [[nodiscard]] uint32_t read32(const Dev& d, uint16_t off) const;
  [[nodiscard]] uint16_t read16(const Dev& d, uint16_t off) const;
  [[nodiscard]] uint8_t read8(const Dev& d, uint16_t off) const;
  void write32(const Dev& d, uint16_t off, uint32_t value) const;
  void write16(const Dev& d, uint16_t off, uint16_t value) const;

  /* Next free PCI address for BAR assignment (CPU address may differ). */
  uint64_t mmio32_next_ = BOARD_PCIE_MMIO32_PCI_BASE;
};

extern Pci pci;
