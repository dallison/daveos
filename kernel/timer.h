#ifndef DAVEOS_TIMER_H_
#define DAVEOS_TIMER_H_

#include <stdint.h>

/* Generic timer (CNTP) driving the 100 Hz scheduler tick. */
class Timer {
 public:
  void init();
  void handle_irq();

  volatile uint32_t ticks = 0;
};

extern Timer timer;

#endif /* DAVEOS_TIMER_H_ */
