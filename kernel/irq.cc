#include "irq.h"

#include "board.h"
#include "el0.h"
#include "gic.h"
#include "irq_registry.h"
#include "timer.h"
#include "uart.h"

namespace {
bool g_irq_from_el0 = false;
}

bool irq_from_el0() { return g_irq_from_el0; }

extern "C" void irq_handle(TrapFrame* tf) {
  g_irq_from_el0 = tf != nullptr && trap_from_el0(tf) != 0;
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
