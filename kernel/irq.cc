#include "irq.h"

#include "board.h"
#include "gic.h"
#include "irq_registry.h"
#include "timer.h"
#include "uart.h"

extern "C" void irq_handle(void) {
  uint32_t iar = gic.acknowledge();
  uint32_t id = iar & 0x3ffu;

  if (!IrqRegistry::dispatch(id)) {
    /* Fallback before builtin irq_core registers (very early). */
    if (id == IRQ_CNTP) {
      timer.handle_irq();
    } else if (id == IRQ_UART0) {
      uart.handle_irq();
    }
  }

  if (id < 1020u) {
    gic.eoi(iar);
  }
}
