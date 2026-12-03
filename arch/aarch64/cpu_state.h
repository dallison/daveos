#pragma once

#include <stdint.h>

/*
 * Arch-private per-CPU state, embedded in CpuLocal (kernel/thread.h).
 * Portable code never reads these fields; arch code reaches them through
 * this_cpu()->arch.
 */
struct CpuArchState {
  /* GICv3 redistributor RD frame for this CPU; 0 until init_cpu() finds it. */
  uintptr_t gicr = 0;
};
