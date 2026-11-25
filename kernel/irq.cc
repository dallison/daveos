#include "irq.h"

#include "gic.h"
#include "timer.h"

extern "C" void irq_handle(void) {
  uint32_t iar = Gic::acknowledge();
  uint32_t id = iar & 0x3ffu;

  if (id == IRQ_CNTP) {
    Timer::handle_irq();
  }

  if (id < 1020u) {
    Gic::eoi(iar);
  }
}
