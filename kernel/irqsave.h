#pragma once

#include "cpu.h"

#include <stdint.h>

/*
 * RAII IRQ critical section for the uniprocessor kernel. Disables IRQs on
 * construction and restores the previous mask state on destruction, so
 * sections nest safely (including calls from an IRQ handler).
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

