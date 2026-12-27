#include "irq.h"

#include "board.h"
#include "cpu.h"
#include "intc.h"
#include "irq_registry.h"
#include "klock.h"
#include "kstat.h"
#include "perf.h"
#include "thread.h"
#include "timer.h"
#include "tombstone.h"
#include "trapframe.h"
#include "uart.h"

bool irq_from_el0() { return this_cpu()->irq_from_el0 != 0; }

extern "C" void irq_handle(TrapFrame* tf) {
  this_cpu()->irq_from_el0 = tf != nullptr && trap_from_el0(tf) != 0 ? 1u : 0u;
  uint32_t token = Intc::acknowledge();
  uint32_t id = Intc::irq_of(token);
  if (Intc::is_spurious(id)) {
    KStat::note_spurious();
    return;
  }

  /* SGIs are IPIs: 0 wakes an idle CPU, 1 asks CPU 0 to reprogram its timer. */
  if (id < 16u) {
    KStat::note_ipi(id);
    if (id == 1u && this_cpu()->index == 0) {
      timer.reprogram();
    }
    Intc::eoi(token);
    return;
  }

  KStat::note_irq(id);

  if (!IrqRegistry::dispatch(id)) {
    /* Fallback before builtin irq_core registers (very early). */
    if (id == BOARD_IRQ_TIMER) {
      timer.handle_irq();
    } else if (id == BOARD_IRQ_UART0) {
      uart.handle_irq();
    }
  }

  if (id == BOARD_IRQ_TIMER) {
    Perf::sample(tf);
  }

  Intc::eoi(token);
}

extern "C" uint64_t sched_from_irq(uint64_t sp);
extern "C" uint64_t irq_deliver_signals(uint64_t sp);

/* Acquire the kernel lock, run the IRQ, maybe switch, then drop the lock
 * unless the switch handed it to the incoming thread. */
extern "C" uint64_t irq_entry(uint64_t sp) {
  if (kernel_panicking()) {
    CpuLocal* cpu = this_cpu();
    if (cpu == nullptr || cpu->index != kernel_panic_cpu()) {
      for (;;) {
        cpu_wait_for_interrupt();
      }
    }
  }
  Thread* self = scheduler.current;
  kernel_lock.acquire();
  sched_drain_deferred_kstacks();
  irq_handle(reinterpret_cast<TrapFrame*>(sp));
  /* A userspace thread interrupted here may have just been signaled (the
   * keyboard posts SIGINT from this IRQ). Deliver that before scheduling
   * so the compositor does not run another frame first. */
  if (this_cpu()->irq_from_el0 != 0) {
    sp = irq_deliver_signals(sp);
    if (scheduler.current != self) {
      return sp;
    }
  }
  sp = sched_from_irq(sp);
  sp = irq_deliver_signals(sp);
  /* A switch already left the lock held for the incoming thread, or
   * dropped it. Releasing here would undo that. */
  if (scheduler.current == self) {
    kernel_lock.release();
  }
  return sp;
}
