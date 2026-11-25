#include "timer.h"

#include "gic.h"
#include "thread.h"
#include "uart.h"

/* Assembly helpers (timer_asm.S). */
extern "C" {
uint64_t timer_get_freq(void);
void timer_program(uint64_t ticks);
void timer_enable(void);
}

/* Scheduling tick rate (Hz). 100 Hz → 10 ms quantum for delays. */
#define SCHED_HZ 100u

void Timer::init() {
  gic.init();
  gic.enable_irq(IRQ_CNTP);
  uart.init_irq();
  timer_program(timer_get_freq() / SCHED_HZ);
  timer_enable();
  /* IRQs stay masked until scheduler.start / explicit enable. */
}

void Timer::handle_irq() {
  ticks++;
  timer_program(timer_get_freq() / SCHED_HZ);
  scheduler.on_tick();
}

Timer timer;
