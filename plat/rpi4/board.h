#pragma once

#include <stdint.h>

/*
 * Raspberry Pi 4 Model B (BCM2711), low-peripheral mode.
 *
 * Physical RAM starts at 0. The kernel is linked in the TTBR1 high half
 * (KERNEL_VA_BASE + PA). U-Boot loads the ELF near 0x80000 and passes the
 * firmware DTB in x0.
 */

#define BOARD_NAME "rpi4"

#define KERNEL_VA_BASE UINT64_C(0xffffff8000000000)

#define BOARD_RAM_BASE_PHYS UINT64_C(0x00000000)
#define BOARD_RAM_SIZE UINT64_C(0x40000000) /* 1 GiB fallback */
#define BOARD_RAM_MAP_MAX ((UINT64_C(8)) << 30) /* early map up to 8 GiB */
#define BOARD_RAM_BASE (KERNEL_VA_BASE + BOARD_RAM_BASE_PHYS)

/* BCM2711 PL011 UART0 (GPIO 14/15) in the ARM physical window. */
#define BOARD_UART0_BASE_PHYS UINT64_C(0xfe201000)
#define BOARD_UART0_BASE (KERNEL_VA_BASE + BOARD_UART0_BASE_PHYS)
/* Raspberry Pi firmware typically clocks PL011 at 48 MHz. */
#define BOARD_UART_CLK_HZ 48000000u
#define BOARD_UART_DEFAULT_BAUD 115200u

/* No virtio-mmio on bare metal; keep symbols so shared drivers compile. */
#define BOARD_VIRTIO_MMIO_BASE_PHYS UINT64_C(0)
#define BOARD_VIRTIO_MMIO_BASE (KERNEL_VA_BASE + BOARD_VIRTIO_MMIO_BASE_PHYS)
#define BOARD_VIRTIO_MMIO_SIZE UINT64_C(0x200)
#define BOARD_VIRTIO_MMIO_COUNT 0u

/* GICv2 (GIC-400) on BCM2711. */
#define BOARD_GICD_BASE_PHYS UINT64_C(0xff841000)
#define BOARD_GICC_BASE_PHYS UINT64_C(0xff842000)
#define BOARD_GICR_BASE_PHYS UINT64_C(0) /* unused (GICv2) */
#define BOARD_GICD_BASE (KERNEL_VA_BASE + BOARD_GICD_BASE_PHYS)
#define BOARD_GICC_BASE (KERNEL_VA_BASE + BOARD_GICC_BASE_PHYS)
#define BOARD_GICR_BASE (KERNEL_VA_BASE + BOARD_GICR_BASE_PHYS)

/*
 * BCM2711 PCIe root complex. Config cycles use the controller's index/data
 * port, not an ECAM window. CPU physical 0x6_0000_0000 is translated to PCI
 * memory 0xf8000000, which is the address programmed into device BARs.
 * The inbound DMA window is 4 GiB at PCI address 0, which is the power-of-two
 * size of the Pi 4's 3 GiB dma-range. xHCI rings are allocated below 2 GiB.
 */
#define BOARD_PCIE_ECAM_BASE_PHYS UINT64_C(0)
#define BOARD_PCIE_ECAM_SIZE UINT64_C(0)
#define BOARD_PCIE_MMIO32_BASE_PHYS UINT64_C(0x600000000)
#define BOARD_PCIE_MMIO32_PCI_BASE UINT64_C(0xf8000000)
#define BOARD_PCIE_MMIO32_SIZE UINT64_C(0x04000000)
#define BOARD_PCIE_DMA_WINDOW UINT64_C(0x100000000)
#define BOARD_PCIE_DMA_LIMIT UINT64_C(0x80000000)
/* VL805 INTA is GIC SPI 143. */
#define BOARD_IRQ_PCI_BASE (32u + 143u)

#define BOARD_IRQ_TIMER 30u /* PPI 14 */

/* BCM2711 serial@7e201000: GIC SPI 121, not legacy GPU interrupt 57. */
#define BOARD_IRQ_UART0 (32u + 121u)

/* SCB ethernet@7d580000, default queue interrupt (SPI 157). The PHY on
 * the 4B is at MDIO address 1 and uses RGMII with RX delay in the PHY. */
#define BOARD_GENET_BASE_PHYS UINT64_C(0xfd580000)
#define BOARD_GENET_BASE (KERNEL_VA_BASE + BOARD_GENET_BASE_PHYS)
#define BOARD_IRQ_GENET (32u + 157u)
#define BOARD_GENET_PHY 1u
#define BOARD_GENET_NODE "ethernet@7d580000"

#define BOARD_IRQ_VIRTIO_BASE 0u

/* BCM2711 Arasan SDHCI (eMMC2 / SD card). */
#define BOARD_SDHCI_BASE_PHYS UINT64_C(0xfe340000)
#define BOARD_SDHCI_BASE (KERNEL_VA_BASE + BOARD_SDHCI_BASE_PHYS)

/* BCM2711 mmcnr (Broadcom SDIO for CYW43455 WiFi). */
#define BOARD_SDIO_BASE_PHYS UINT64_C(0xfe300000)
#define BOARD_SDIO_BASE (KERNEL_VA_BASE + BOARD_SDIO_BASE_PHYS)
#define BOARD_IRQ_SDIO (32u + 126u)

/* BCM2711 GPIO registers. */
#define BOARD_GPIO_BASE_PHYS UINT64_C(0xfe200000)
#define BOARD_GPIO_BASE (KERNEL_VA_BASE + BOARD_GPIO_BASE_PHYS)

/* BCM2711 Power Management / Watchdog controller (reboot / power-off). */
#define BOARD_PM_BASE_PHYS UINT64_C(0xfe100000)
#define BOARD_PM_BASE (KERNEL_VA_BASE + BOARD_PM_BASE_PHYS)

/*
 * Fallback FDT PA if x0 is zero. U-Boot should pass a real DTB; this is only
 * a last-resort address below 64 MiB of RAM.
 */
#define BOARD_FDT_FALLBACK_PHYS UINT64_C(0x01f00000)

/* Preferred physical load / link base for the kernel image. */
#define BOARD_KERNEL_LOAD_PHYS UINT64_C(0x00080000)

static inline uintptr_t phys_to_virt(uintptr_t pa) {
  return pa + KERNEL_VA_BASE;
}

static inline uintptr_t virt_to_phys(uintptr_t va) {
  return va - KERNEL_VA_BASE;
}
