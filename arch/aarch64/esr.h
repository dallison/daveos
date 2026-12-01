#pragma once

#include <stdint.h>

/*
 * Decoded ESR_EL1 for a synchronous exception. Signal numbers match the
 * Linux values DaveOS uses (SIGILL 4, SIGTRAP 5, SIGBUS 7, SIGFPE 8,
 * SIGSEGV 11). |sig| is 0 when the class is not a fault (SVC).
 *
 * |level| is the page-table level, or -1 for a level -1 walk fault, or -2
 * when the class has no level. |rt| is the syndrome transfer register when
 * the ISS is valid, or 32 when it is not. |fsc| is the fault status code,
 * or 64 when the class has none.
 */
struct FaultDecode {
  unsigned ec;
  int sig;
  const char* sig_name;
  const char* sig_text;
  const char* kind;
  const char* detail;
  const char* access;
  int level;
  bool far_valid;
  unsigned rt;
  bool rt64;
  unsigned acc_bytes;
  uint32_t imm;
  bool has_imm;
  unsigned fsc;
};

/* Decode ESR_EL1 into a signal and a short reason. Strings are static. */
FaultDecode fault_decode(uint64_t esr);
