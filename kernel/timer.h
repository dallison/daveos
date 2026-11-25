#pragma once

#include <stdint.h>

/* Generic timer (CNTP) driving the 100 Hz scheduler tick. */
class Timer {
 public:
  void init();
  void handle_irq();

  volatile uint32_t ticks = 0;
};

extern Timer timer;

