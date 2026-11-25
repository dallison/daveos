#include "gic.h"

void Gic::init() {
  /* Forward group-0/1 interrupts; accept all priorities on this CPU. */
  reg(dist_, 0x000) = 1u;
  reg(cpu_, 0x004) = 0xffu; /* PMR */
  reg(cpu_, 0x000) = 1u;    /* CTLR */
}

void Gic::enable_irq(unsigned int id) {
  unsigned int r = id / 32u;
  unsigned int bit = id % 32u;
  unsigned int pri_reg = id / 4u;
  unsigned int pri_shift = (id % 4u) * 8u;

  /* Mid priority (lower numeric value = higher priority). */
  uint32_t& pri = reg(dist_, 0x400 + 4u * pri_reg);
  pri &= ~(0xffu << pri_shift);
  pri |= (0xa0u << pri_shift);

  reg(dist_, 0x100 + 4u * r) = 1u << bit; /* ISENABLER */
}

uint32_t Gic::acknowledge() { return reg(cpu_, 0x00c); }

void Gic::eoi(uint32_t iar) { reg(cpu_, 0x010) = iar; }

Gic gic;
