#pragma once

#include <stddef.h>
#include <stdint.h>

struct TrapFrame;

/*
 * Synchronous exception classes the portable kernel dispatches on. The arch
 * decodes the syndrome; the caller still checks which EL the trap came from.
 */
enum class SyncTrap : uint8_t {
  Svc,       /* system call */
  SoftStep,  /* single-step completed (EL0) */
  Brk,       /* AArch64 brk instruction (EL0 software breakpoint) */
  PageFault, /* instruction or data abort (lower EL) */
  Other,
};

/* Classify a synchronous-exception syndrome (AArch64: ESR_EL1). */
SyncTrap sync_trap_class(uint64_t syndrome);

/* True when a lower-EL data abort was a write (ESR.WnR). */
bool fault_is_write(uint64_t syndrome);

/* Lower-EL data permission fault, not an alignment or external abort. */
bool fault_is_data_permission(uint64_t syndrome);

/* A lower-EL instruction or data abort due to a missing translation. */
bool fault_is_translation(uint64_t syndrome);

/* True when the abort was an instruction fetch. */
bool fault_is_exec(uint64_t syndrome);

/* True when the trap was an undefined instruction. */
bool fault_is_undefined(uint64_t syndrome);

/* Program counter saved in the trap frame. */
uint64_t fault_trap_pc(const TrapFrame* tf);

/*
 * Architecture register, SIMD, backtrace, and instruction dump for a
 * tombstone. |append| / |appendf| write text; |mapped| reports whether a
 * kernel VA range is safe to read.
 */
using FaultDumpAppend = void (*)(void* ctx, const char* s);
using FaultDumpAppendF = void (*)(void* ctx, const char* fmt, ...);
using FaultDumpMapped = bool (*)(void* ctx, uint64_t va, size_t n);
void fault_dump_trap(const TrapFrame* tf, uint64_t syndrome, uint64_t far,
                     uint64_t sp, void* ctx, FaultDumpAppend append,
                     FaultDumpAppendF appendf, FaultDumpMapped mapped);

/* Signal a synchronous fault delivers; sig is 0 when it is not a fault. */
struct FaultSignal {
  int sig;
  const char* name;
  const char* text;
};
FaultSignal fault_signal(uint64_t syndrome);

/*
 * Arch part of the fault dump: the faulting instruction (when it is a
 * load/store), the decoded reason, pc and sp, the far/syndrome registers and
 * the saved program state.
 */
void fault_print_syndrome(const TrapFrame* tf, uint64_t syndrome, uint64_t far,
                          uint64_t sp, bool user);

/* Arch general-purpose register dump for the faulting context. */
void fault_print_regs(const TrapFrame* tf, uint64_t sp);

/* Arch frame-chain backtrace starting at the trap frame's frame pointer. */
void fault_print_backtrace(const TrapFrame* tf, bool user);

/*
 * Fatal EL0 synchronous exception. Prints the signal, the decoded syndrome,
 * the general-purpose registers, and a backtrace, then exits the current
 * process with status 128+signal.
 *
 * Returns the trap-frame pointer the vector stub should resume (the
 * block_switch result).
 */
uint64_t fault_kill_user(TrapFrame* tf, uint64_t syndrome);

/* EL1 synchronous exception. Same dump, then the caller halts. */
void fault_report_kernel(const TrapFrame* tf, uint64_t syndrome, uint64_t far);
