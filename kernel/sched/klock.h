#pragma once

#include <stdint.h>

struct Thread;

/*
 * One sleepable kernel lock. Syscalls, faults, and IRQs from EL0 take it;
 * a kernel thread holds it whenever it runs. IrqSave stays a local DAIF
 * mask — it must not become this lock, because a thread can block while
 * an IrqSave is still on its stack.
 *
 * Depth is per CPU. The owner re-enters from an IRQ without spinning.
 * schedule() may drop the ticket across a switch and take it again for
 * the incoming thread after the scheduler lock is released. IRQs stay
 * masked across that gap.
 */
class KernelLock {
 public:
  void acquire();
  void release();
  /*
   * prev is leaving the CPU. When |attribute| is set, prev->bkl_depth
   * remembers the hold so a later resume takes the lock again. EL0
   * preemption passes false: the hold belongs to the interrupt, not the
   * user thread.
   */
  void handoff(Thread* prev, Thread* next, bool attribute);

 private:
  /* Defined in klock.cc; ticket lives with the class there. */
};

extern KernelLock kernel_lock;
