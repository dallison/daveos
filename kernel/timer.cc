#include "timer.h"

#include "gic.h"
#include "thread.h"

volatile uint32_t Timer::ticks;

/* Assembly helpers (timer_asm.S). */
extern "C" {
uint64_t timer_get_freq(void);
void timer_program(uint64_t ticks);
void timer_enable(void);
void cpu_enable_irqs(void);
}

/* Scheduling tick rate (Hz). 100 Hz → 10 ms quantum for delays. */
#define SCHED_HZ 100u

void Timer::init() {
  Gic::init();
  Gic::enable_irq(IRQ_CNTP);
  timer_program(timer_get_freq() / SCHED_HZ);
  timer_enable();
  /* IRQs stay masked until Scheduler::start / explicit enable. */
}

void Timer::handle_irq() {
  Timer::ticks++;
  timer_program(timer_get_freq() / SCHED_HZ);
  Scheduler::on_tick();
}
