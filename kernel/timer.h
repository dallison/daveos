#ifndef DAVEOS_TIMER_H_
#define DAVEOS_TIMER_H_

#include <stdint.h>

/* Generic timer (CNTP) driving the 100 Hz scheduler tick. */
class Timer {
 public:
  static void init();
  static void handle_irq();

  /* Incremented once per timer IRQ. */
  static volatile uint32_t ticks;
};

#endif /* DAVEOS_TIMER_H_ */
