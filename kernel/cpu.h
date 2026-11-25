#ifndef DAVEOS_CPU_H_
#define DAVEOS_CPU_H_

#include <stdint.h>

/*
 * AArch64 CPU helpers (timer_asm.S / context.S). Prefer IrqSave (irqsave.h)
 * over bare disable/enable so critical sections nest.
 */
extern "C" {

void cpu_enable_irqs(void);
void cpu_disable_irqs(void);

/* Save DAIF, mask IRQs; pair with cpu_irq_restore. */
[[nodiscard]] uint64_t cpu_irq_save(void);
void cpu_irq_restore(uint64_t daif);

void cpu_wfi(void);
uint64_t cpu_get_tpidr_el0(void);
uint64_t cpu_get_sp_el0(void);
void cpu_set_sp_el0(uint64_t sp);
uint64_t cpu_get_far_el1(void);

}

#endif /* DAVEOS_CPU_H_ */
