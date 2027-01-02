#pragma once

#include <stdint.h>

/* AArch64 primitives used by the portable loader code in ld-daveos.c. */

/* TLS base of the calling thread. */
static inline uintptr_t thread_pointer(void) {
  uintptr_t tp;
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
  return tp;
}
