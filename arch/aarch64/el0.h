#ifndef DAVEOS_EL0_H_
#define DAVEOS_EL0_H_

#include <stdint.h>

#include "thread.h"

/* True if the trap frame was taken from EL0 (SPSR.M == EL0t). */
static inline int trap_from_el0(const TrapFrame* tf) {
  return (tf->spsr & 0xfu) == 0u;
}

extern "C" {

/*
 * Drop to EL0 with entry PC, user stack top, and x0=arg.
 * Returns when the EL0 program calls EXIT/ABORT (or THREAD_EXIT).
 */
int64_t enter_el0(void (*entry)(void), void* user_sp_top, uint64_t arg);

/* Internal: abandon the EL0 trap frame and return from enter_el0. */
__attribute__((noreturn)) void el0_resume_kernel(void);
}

#endif /* DAVEOS_EL0_H_ */
