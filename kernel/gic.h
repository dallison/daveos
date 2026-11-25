#ifndef DAVEOS_GIC_H_
#define DAVEOS_GIC_H_

#include <stdint.h>

/* QEMU virt GICv2 distributor / CPU interface. */
#define GICD_BASE 0x08000000UL
#define GICC_BASE 0x08010000UL

/* PPI 14 = non-secure EL1 physical timer → INTID 30. */
#define IRQ_CNTP 30u

void gic_init(void);
void gic_enable_irq(unsigned int id);
uint32_t gic_acknowledge(void);
void gic_eoi(uint32_t iar);

#endif /* DAVEOS_GIC_H_ */
