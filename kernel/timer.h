#ifndef DAVEOS_TIMER_H_
#define DAVEOS_TIMER_H_

#include <stdint.h>

void timer_init(void);
void timer_handle_irq(void);

/* Incremented once per second by the timer IRQ. */
extern volatile uint32_t timer_ticks;

#endif /* DAVEOS_TIMER_H_ */
