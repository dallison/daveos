#pragma once

#include <stdint.h>

/*
 * QEMU `virt` machine (cortex-a72).
 *
 * Physical RAM is at 0x40000000. The kernel is linked in the TTBR1 high
 * half (KERNEL_VA_BASE + PA) so user TTBR0 need not clone identity maps.
 */

#define BOARD_NAME "qemu-virt"

/* Top VA region for T1SZ=25 (4K): 0xffffff80_00000000 … */
#define KERNEL_VA_BASE UINT64_C(0xffffff8000000000)

#define BOARD_RAM_BASE_PHYS UINT64_C(0x40000000)
/*
 * Fallback usable RAM when FDT / daveos.ram_mb= are absent (legacy boots).
 * Early MMU maps up to BOARD_RAM_MAP_MAX; PhysMem::init selects the real
 * size from firmware. MAP_MAX is the TTBR1 Normal window (not a hard
 * machine limit beyond the 39-bit high half).
 */
#define BOARD_RAM_SIZE UINT64_C(0x20000000) /* 512 MiB */
/* Early Normal map ceiling: remaining 1 GiB L1 slots under T1SZ=25 (~511 GiB). */
#define BOARD_RAM_MAP_MAX ((UINT64_C(511)) << 30)
#define BOARD_RAM_BASE (KERNEL_VA_BASE + BOARD_RAM_BASE_PHYS)

#define BOARD_UART0_BASE_PHYS UINT64_C(0x09000000)
#define BOARD_UART0_BASE (KERNEL_VA_BASE + BOARD_UART0_BASE_PHYS)
/* PL011 reference clock. QEMU virt uses 24 MHz; baud is ignored by QEMU. */
#define BOARD_UART_CLK_HZ 24000000u
#define BOARD_UART_DEFAULT_BAUD 115200u

/* QEMU virt virtio-mmio: 32 slots of 0x200 at 0x0a000000. */
#define BOARD_VIRTIO_MMIO_BASE_PHYS UINT64_C(0x0a000000)
#define BOARD_VIRTIO_MMIO_BASE (KERNEL_VA_BASE + BOARD_VIRTIO_MMIO_BASE_PHYS)
#define BOARD_VIRTIO_MMIO_SIZE UINT64_C(0x200)
#define BOARD_VIRTIO_MMIO_COUNT 32u

#define BOARD_GICD_BASE_PHYS UINT64_C(0x08000000)
#define BOARD_GICC_BASE_PHYS UINT64_C(0x08010000)
/* GICv3 redistributor RD frame for CPU0 (SGI/PPI frame at +0x10000). */
#define BOARD_GICR_BASE_PHYS UINT64_C(0x080a0000)
#define BOARD_GICD_BASE (KERNEL_VA_BASE + BOARD_GICD_BASE_PHYS)
#define BOARD_GICC_BASE (KERNEL_VA_BASE + BOARD_GICC_BASE_PHYS)
#define BOARD_GICR_BASE (KERNEL_VA_BASE + BOARD_GICR_BASE_PHYS)

/*
 * PCIe ECAM (pci-host-ecam-generic): config space for bus 0..255, 256 MiB.
 * The 32-bit memory window is where DaveOS assigns BARs (firmware is not run).
 */
#define BOARD_PCIE_ECAM_BASE_PHYS UINT64_C(0x4010000000)
#define BOARD_PCIE_ECAM_SIZE UINT64_C(0x10000000)
#define BOARD_PCIE_MMIO32_BASE_PHYS UINT64_C(0x10000000)
#define BOARD_PCIE_MMIO32_PCI_BASE BOARD_PCIE_MMIO32_BASE_PHYS
#define BOARD_PCIE_MMIO32_SIZE UINT64_C(0x2eff0000)

/*
 * PCI INTx: SPI 3..6 → INTID 35..38. Device d, pin p (0 = INTA) uses
 * SPI 3 + ((d + p) % 4), as in the QEMU virt FDT interrupt-map.
 */
#define BOARD_IRQ_PCI_BASE 35u

/* PPI 14 = non-secure EL1 physical timer → INTID 30 (the scheduler tick). */
#define BOARD_IRQ_TIMER 30u

/* QEMU virt UART0 is SPI 1 → INTID 33. */
#define BOARD_IRQ_UART0 33u

/*
 * virtio-mmio transports: SPI 16+i → INTID 48+i (slot i at
 * BOARD_VIRTIO_MMIO_BASE + i * BOARD_VIRTIO_MMIO_SIZE).
 */
#define BOARD_IRQ_VIRTIO_BASE 48u

/*
 * Fallback FDT PA when firmware leaves x0==0 (non-Linux ELF -kernel, or
 * U-Boot bootelf). Launchers load a tiny bootargs DTB here via
 * `-device loader`. This is the first byte past the kernel link window
 * (RAM base + link.ld MEMORY LENGTH, 192 MiB). A larger image fails the
 * link instead of covering the DTB. U-Boot stages kernel.elf at
 * 0x43000000 and boots with -m 512, so this stays below 0x60000000.
 */
#define BOARD_FDT_FALLBACK_PHYS UINT64_C(0x4c000000)

static inline uintptr_t phys_to_virt(uintptr_t pa) {
  return pa + KERNEL_VA_BASE;
}

static inline uintptr_t virt_to_phys(uintptr_t va) {
  return va - KERNEL_VA_BASE;
}

