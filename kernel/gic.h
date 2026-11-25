#ifndef DAVEOS_GIC_H_
#define DAVEOS_GIC_H_

#include <stdint.h>

#include "board.h"

#define GICD_BASE BOARD_GICD_BASE
#define GICC_BASE BOARD_GICC_BASE
#define IRQ_CNTP BOARD_IRQ_CNTP

/* GICv2 distributor / CPU interface. */
class Gic {
 public:
  static void init();
  static void enable_irq(unsigned int id);
  static uint32_t acknowledge();
  static void eoi(uint32_t iar);
};

#endif /* DAVEOS_GIC_H_ */
