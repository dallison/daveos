#ifndef DAVEOS_SVC_H_
#define DAVEOS_SVC_H_

#include "thread.h"

#include <stdint.h>

/*
 * DaveCC guest syscall ABI (davecc_guest_syscalls.h):
 *   number in x16, args in x0–x5, return in x0, entered via svc #0.
 */

/* Handle SVC from a trap frame. May switch threads; returns the SP to restore. */
uint64_t syscall_dispatch(TrapFrame *tf);

/* Sync vector entry: SVC → dispatch, anything else → halt. Returns SP. */
uint64_t exception_sync_entry(uint64_t esr, uint64_t sp);

#endif /* DAVEOS_SVC_H_ */
