#pragma once

#include <stdint.h>

/*
 * AArch64 EL0/EL1 trap frame (saved by vectors.S / context.S).
 * Other ISAs provide their own trapframe.h under arch/<isa>/.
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
