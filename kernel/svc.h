#pragma once

#include "thread.h"

#include <stdint.h>

/*
 * DaveOS native syscall ABI (Linux aarch64 convention):
 *   number in x8, args in x0–x5, return in x0, entered via svc #0.
 * Linux-shaped calls use __NR_*; DaveOS-only calls use DAVEOS_SYS_BASE+.
 */

/* Sync vector entry: SVC → dispatch, anything else → halt. Returns SP.
 * Called from context.S, so keeps C linkage. */
extern "C" uint64_t exception_sync_entry(uint64_t esr, uint64_t sp);
