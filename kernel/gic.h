#ifndef DAVEOS_GIC_H_
#define DAVEOS_GIC_H_

#include <stdint.h>

#include "board.h"

#define GICD_BASE BOARD_GICD_BASE
#define GICC_BASE BOARD_GICC_BASE
#define IRQ_CNTP BOARD_IRQ_CNTP

void gic_init(void);
void gic_enable_irq(unsigned int id);
uint32_t gic_acknowledge(void);
void gic_eoi(uint32_t iar);

#endif /* DAVEOS_GIC_H_ */
