#ifndef DAVEOS_GIC_H_
#define DAVEOS_GIC_H_

#include <stdint.h>

#include "board.h"

#define GICD_BASE BOARD_GICD_BASE
#define GICC_BASE BOARD_GICC_BASE
#define IRQ_CNTP BOARD_IRQ_CNTP

/* GICv2 distributor / CPU interface for one CPU. */
class Gic {
 public:
  void init();
  void enable_irq(unsigned int id);
  uint32_t acknowledge();
  void eoi(uint32_t iar);

 private:
  volatile uint32_t& reg(uintptr_t base, uint32_t off) {
    return *reinterpret_cast<volatile uint32_t*>(base + off);
  }

  /* In-class init: boot.S does not run C++ global constructors. */
  uintptr_t dist_ = BOARD_GICD_BASE;
  uintptr_t cpu_ = BOARD_GICC_BASE;
};

extern Gic gic;

#endif /* DAVEOS_GIC_H_ */
