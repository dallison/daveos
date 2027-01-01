#pragma once

#include <stdint.h>

/* AArch64 primitives used by the portable vDSO code. */

/* Free-running system counter; vvar |freq| gives its rate in Hz. */
static inline uint64_t vdso_counter(void) {
  uint64_t v;
  __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
  return v;
}
