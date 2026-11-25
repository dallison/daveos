#include "timer.h"

#include "gic.h"

volatile uint32_t timer_ticks;

/* Assembly helpers (timer_asm.S). */
uint64_t timer_get_freq(void);
void timer_program(uint64_t ticks);
void timer_enable(void);
void cpu_enable_irqs(void);
void cpu_wfi(void);

void timer_init(void) {
  gic_init();
  gic_enable_irq(IRQ_CNTP);
  timer_program(timer_get_freq()); /* ~1 second */
  timer_enable();
  cpu_enable_irqs();
}

void timer_handle_irq(void) {
  timer_ticks++;
  timer_program(timer_get_freq());
}
