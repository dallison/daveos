#include "irq.h"

#include "board.h"
#include "el0.h"
#include "gic.h"
#include "irq_registry.h"
#include "klock.h"
#include "thread.h"
#include "timer.h"
#include "uart.h"

bool irq_from_el0() { return this_cpu()->irq_from_el0 != 0; }

extern "C" void irq_handle(TrapFrame* tf) {
  this_cpu()->irq_from_el0 = tf != nullptr && trap_from_el0(tf) != 0 ? 1u : 0u;
  uint32_t iar = gic.acknowledge();
  uint32_t id = iar & 0x3ffu;

  /* SGIs are IPIs: 0 wakes an idle CPU, 1 asks CPU 0 to reprogram CNTP. */
  if (id < 16u) {
    if (id == 1u && this_cpu()->index == 0) {
      timer.reprogram();
    }
    if (id < 1020u) {
      gic.eoi(iar);
    }
    return;
  }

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

extern "C" uint64_t sched_from_irq(uint64_t sp);
extern "C" uint64_t irq_deliver_signals(uint64_t sp);

/* Acquire the kernel lock, run the IRQ, maybe switch, then drop the lock
 * unless the switch handed it to the incoming thread. */
extern "C" uint64_t irq_entry(uint64_t sp) {
  Thread* self = scheduler.current;
  kernel_lock.acquire();
  irq_handle(reinterpret_cast<TrapFrame*>(sp));
  sp = sched_from_irq(sp);
  sp = irq_deliver_signals(sp);
  /* A switch already left the lock held for the incoming thread, or
   * dropped it. Releasing here would undo that. */
  if (scheduler.current == self) {
    kernel_lock.release();
  }
  return sp;
}
