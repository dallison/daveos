#include "timer.h"

#include "gic.h"
#include "thread.h"

volatile uint32_t timer_ticks;

/* Assembly helpers (timer_asm.S). */
uint64_t timer_get_freq(void);
void timer_program(uint64_t ticks);
void timer_enable(void);
void cpu_enable_irqs(void);

/* Scheduling tick rate (Hz). 100 Hz → 10 ms quantum for delays. */
#define SCHED_HZ 100u

void timer_init(void) {
  gic_init();
  gic_enable_irq(IRQ_CNTP);
  timer_program(timer_get_freq() / SCHED_HZ);
  timer_enable();
  /* IRQs stay masked until sched_start / explicit enable. */
}

void timer_handle_irq(void) {
  timer_ticks++;
  timer_program(timer_get_freq() / SCHED_HZ);
  sched_on_tick();
}
