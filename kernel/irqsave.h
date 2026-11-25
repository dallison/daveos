#ifndef DAVEOS_IRQSAVE_H_
#define DAVEOS_IRQSAVE_H_

#include "cpu.h"

#include <stdint.h>

/*
 * RAII IRQ critical section for the uniprocessor kernel. Disables IRQs on
 * construction and restores the previous DAIF on destruction, so sections
 * nest safely (including calls from an IRQ handler where I is already set).
 *
 * Do not hold across intentional long sleeps except when the block path
 * itself requires IRQs masked until the trap frame is saved (join/delay);
 * eret restores PSTATE from SPSR, then ~IrqSave restores the saved DAIF.
 */
class IrqSave {
 public:
  IrqSave() noexcept : daif_(cpu_irq_save()) {}
  ~IrqSave() { cpu_irq_restore(daif_); }

  IrqSave(const IrqSave&) = delete;
  IrqSave& operator=(const IrqSave&) = delete;
  IrqSave(IrqSave&&) = delete;
  IrqSave& operator=(IrqSave&&) = delete;

 private:
  uint64_t daif_;
};

#endif /* DAVEOS_IRQSAVE_H_ */
