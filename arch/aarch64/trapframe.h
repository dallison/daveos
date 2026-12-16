#pragma once

#include <stdint.h>

/*
 * AArch64 EL0/EL1 trap frame (saved by vectors.S / context.S) and the
 * helpers portable kernel code uses to inspect and build it. Other ISAs
 * provide their own trapframe.h under arch/<isa>/ with the same helper names.
 */
#define TRAP_FRAME_SIZE 0x320

struct TrapFrame {
  uint64_t x[31];
  uint64_t elr;
  uint64_t spsr;
  uint64_t pad;
  uint8_t q[32][16];
  uint64_t fpsr;
  uint64_t fpcr;
};

/* SPSR_EL1 fields the kernel sets or reads. */
#define TRAP_SPSR_I (UINT64_C(1) << 7)  /* IRQ masked */
#define TRAP_SPSR_SS (UINT64_C(1) << 21) /* software step pending */
#define TRAP_SPSR_PAN (UINT64_C(1) << 22) /* hardware PAN; kernel returns only */

/* 0, or TRAP_SPSR_PAN once cpu_pan_init has enabled hardware PAN. */
extern "C" uint64_t g_pan_spsr_bit;
#define TRAP_SPSR_M_MASK 0xfu
#define TRAP_SPSR_EL0T 0x0u /* EL0, SP_EL0 */
#define TRAP_SPSR_EL1H 0x5u /* EL1, SP_EL1 */

/* True if the trap frame was taken from EL0 (SPSR.M == EL0t). */
static inline int trap_from_el0(const TrapFrame* tf) {
  return (tf->spsr & TRAP_SPSR_M_MASK) == TRAP_SPSR_EL0T;
}

/* Fresh frame for a user thread: EL0t, IRQs enabled after eret. */
static inline void trap_init_user(TrapFrame* tf) {
  tf->spsr = TRAP_SPSR_EL0T;
}

/* Fresh frame for a kernel thread: EL1h, IRQs enabled after eret. */
static inline void trap_init_kernel(TrapFrame* tf) {
  tf->spsr = TRAP_SPSR_EL1H | g_pan_spsr_bit;
}

/* Process state a user program may request: always EL0t. */
static inline uint64_t trap_user_pstate(uint64_t pstate) {
  return pstate & ~static_cast<uint64_t>(TRAP_SPSR_M_MASK);
}

static inline void trap_set_irq_masked(TrapFrame* tf, bool masked) {
  if (masked) {
    tf->spsr |= TRAP_SPSR_I;
  } else {
    tf->spsr &= ~TRAP_SPSR_I;
  }
}

static inline void trap_set_single_step(TrapFrame* tf, bool on) {
  if (on) {
    tf->spsr |= TRAP_SPSR_SS;
  } else {
    tf->spsr &= ~TRAP_SPSR_SS;
  }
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
