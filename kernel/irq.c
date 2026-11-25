#include "gic.h"
#include "timer.h"

void irq_handle(void) {
  uint32_t iar = gic_acknowledge();
  uint32_t id = iar & 0x3ffu;

  if (id == IRQ_CNTP) {
    timer_handle_irq();
  }

  if (id < 1020u) {
    gic_eoi(iar);
  }
}
