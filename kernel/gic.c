#include "gic.h"

#define REG32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))

#define GICD_CTLR REG32(GICD_BASE + 0x000)
#define GICD_ISENABLER(n) REG32(GICD_BASE + 0x100 + 4u * (n))
#define GICD_IPRIORITYR(n) REG32(GICD_BASE + 0x400 + 4u * (n))

#define GICC_CTLR REG32(GICC_BASE + 0x000)
#define GICC_PMR REG32(GICC_BASE + 0x004)
#define GICC_IAR REG32(GICC_BASE + 0x00c)
#define GICC_EOIR REG32(GICC_BASE + 0x010)

void gic_init(void) {
  /* Forward group-0/1 interrupts; accept all priorities on this CPU. */
  GICD_CTLR = 1u;
  GICC_PMR = 0xffu;
  GICC_CTLR = 1u;
}

void gic_enable_irq(unsigned int id) {
  unsigned int reg = id / 32u;
  unsigned int bit = id % 32u;
  unsigned int pri_reg = id / 4u;
  unsigned int pri_shift = (id % 4u) * 8u;

  /* Mid priority (lower numeric value = higher priority). */
  uint32_t pri = GICD_IPRIORITYR(pri_reg);
  pri &= ~(0xffu << pri_shift);
  pri |= (0xa0u << pri_shift);
  GICD_IPRIORITYR(pri_reg) = pri;

  GICD_ISENABLER(reg) = 1u << bit;
}

uint32_t gic_acknowledge(void) { return GICC_IAR; }

void gic_eoi(uint32_t iar) { GICC_EOIR = iar; }
