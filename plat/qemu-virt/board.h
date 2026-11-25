#ifndef DAVEOS_BOARD_H_
#define DAVEOS_BOARD_H_

/*
 * QEMU `virt` machine (cortex-a72).
 *
 * RAM is loaded at 0x40000000. UART and GICv2 sit in the low MMIO window.
 * Other boards (e.g. Raspberry Pi) will provide their own board.h under
 * plat/<name>/ and be selected with `make BOARD=...`.
 */

#define BOARD_NAME "qemu-virt"

#define BOARD_RAM_BASE 0x40000000UL
#define BOARD_RAM_SIZE 0x08000000UL

#define BOARD_UART0_BASE 0x09000000UL

#define BOARD_GICD_BASE 0x08000000UL
#define BOARD_GICC_BASE 0x08010000UL

/* PPI 14 = non-secure EL1 physical timer → INTID 30. */
#define BOARD_IRQ_CNTP 30u

#endif /* DAVEOS_BOARD_H_ */
