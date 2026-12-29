#include "cpu.h"
#include "safety.h"

#include <stdio.h>

#ifndef DAVEOS_CONFIG_SAFETY
#define DAVEOS_CONFIG_SAFETY 0
#endif

extern "C" uint64_t el2_s2_l1[512];
extern "C" uint32_t el2_monitor_live;

void safety_el2_init() {
#if DAVEOS_CONFIG_SAFETY
  uint64_t el = 0;
  __asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
  if (el2_monitor_live != 0) {
    printf("safety: el2 monitor live s2=%p\n", (void*)el2_s2_l1);
  } else if ((el >> 2) == 2) {
    printf("safety: still at EL2 without monitor tables\n");
  } else {
    printf("safety: el2 monitor not entered (CurrentEL=%llu)\n",
           (unsigned long long)(el >> 2));
  }
#endif
}

extern "C" void el2_sync_handler(uint64_t esr, uint64_t far) {
  (void)esr;
  (void)far;
}
