#pragma once

#include "cpu.h"

#include <stdint.h>

/*
 * RAII local IRQ mask. Disables IRQs on this CPU and restores the previous
 * mask on destruction, so sections nest (including calls from an IRQ).
 * It does not exclude another CPU. Cross-CPU exclusion is the kernel lock
 * taken at EL0 entry, plus the scheduler lock around the ready queues.
 *
 * Do not hold across intentional long sleeps except when the block path
 * itself requires IRQs masked until the trap frame is saved (join/delay);
 * returning to user mode restores PSTATE from the trap frame, then
 * ~IrqSave restores the saved flags.
 */
class IrqSave {
 public:
  IrqSave() noexcept : flags_(cpu_irq_save()) {}
  ~IrqSave() { cpu_irq_restore(flags_); }

  IrqSave(const IrqSave&) = delete;
  IrqSave& operator=(const IrqSave&) = delete;
  IrqSave(IrqSave&&) = delete;
  IrqSave& operator=(IrqSave&&) = delete;

 private:
  uint64_t flags_;
};

