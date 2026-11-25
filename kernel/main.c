#include "timer.h"

#include <stdio.h>

void cpu_wfi(void);

int main(void) {
  printf("Hello from DaveOS\n");

  timer_init();
  printf("timer IRQs armed\n");

  uint32_t seen = 0;
  for (;;) {
    while (timer_ticks == seen) {
      cpu_wfi();
    }
    seen = timer_ticks;
    printf("tick %u\n", (unsigned)seen);
    if (seen >= 3u) {
      printf("timer OK\n");
      for (;;) {
        cpu_wfi();
      }
    }
  }
  return 0;
}
