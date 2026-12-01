#pragma once

#include <stdint.h>

struct TrapFrame;

/*
 * Fatal EL0 synchronous exception. Prints the signal, the decoded ESR,
 * the faulting instruction when it is a load or store, the general-purpose
 * registers, and a frame-pointer backtrace, then exits the current process
 * with status 128+signal.
 *
 * Returns the trap-frame pointer the vector stub should resume (the
 * block_switch result).
 */
uint64_t fault_kill_user(TrapFrame* tf, uint64_t esr);

/* EL1 synchronous exception. Same dump, then the caller halts. */
void fault_report_kernel(const TrapFrame* tf, uint64_t esr, uint64_t far);
