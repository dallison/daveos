#include "irq.h"

#include "gic.h"
#include "timer.h"
#include "uart.h"

extern "C" void irq_handle(void) {
  uint32_t iar = gic.acknowledge();
  uint32_t id = iar & 0x3ffu;

  if (id == IRQ_CNTP) {
    timer.handle_irq();
  } else if (id == IRQ_UART0) {
    uart.handle_irq();
  }

  if (id < 1020u) {
    gic.eoi(iar);
  }
}
