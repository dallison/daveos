#pragma once

#include "abi.h"

#include "kresult.h"
#include "trapframe.h"

#include <stdint.h>

/*
 * Linux-compatible ptrace request / option / event numbers (AArch64).
 * Userspace header: DaveCC <sys/ptrace.h>.
 */

#define DAVEOS_PTRACE_TRACEME 0
#define DAVEOS_PTRACE_PEEKTEXT 1
#define DAVEOS_PTRACE_PEEKDATA 2
#define DAVEOS_PTRACE_POKETEXT 4
#define DAVEOS_PTRACE_POKEDATA 5
#define DAVEOS_PTRACE_CONT 7
#define DAVEOS_PTRACE_KILL 8
#define DAVEOS_PTRACE_SINGLESTEP 9
#define DAVEOS_PTRACE_ATTACH 16
#define DAVEOS_PTRACE_DETACH 17
#define DAVEOS_PTRACE_SYSCALL 24
#define DAVEOS_PTRACE_SETOPTIONS 0x4200
#define DAVEOS_PTRACE_GETEVENTMSG 0x4201
#define DAVEOS_PTRACE_GETREGSET 0x4204
#define DAVEOS_PTRACE_SETREGSET 0x4205

#define DAVEOS_PTRACE_O_TRACESYSGOOD 0x00000001u
#define DAVEOS_PTRACE_O_TRACEFORK 0x00000002u
#define DAVEOS_PTRACE_O_TRACEVFORK 0x00000004u
#define DAVEOS_PTRACE_O_TRACECLONE 0x00000008u
#define DAVEOS_PTRACE_O_TRACEEXEC 0x00000010u
#define DAVEOS_PTRACE_O_TRACEVFORKDONE 0x00000020u
#define DAVEOS_PTRACE_O_TRACEEXIT 0x00000040u
#define DAVEOS_PTRACE_O_MASK 0x0000007fu

#define DAVEOS_PTRACE_EVENT_FORK 1
#define DAVEOS_PTRACE_EVENT_VFORK 2
#define DAVEOS_PTRACE_EVENT_CLONE 3
#define DAVEOS_PTRACE_EVENT_EXEC 4
#define DAVEOS_PTRACE_EVENT_VFORK_DONE 5
#define DAVEOS_PTRACE_EVENT_EXIT 6

#define DAVEOS_NT_PRSTATUS 1
#define DAVEOS_NT_PRFPREG 2
#define DAVEOS_NT_ARM_TLS 0x401

struct DaveOsIovec {
  uintptr_t iov_base;
  uint64_t iov_len;
};

class Process;
struct Thread;

namespace Ptrace {

[[nodiscard]] int64_t sys_ptrace(int64_t request, int64_t pid, int64_t addr,
                                 int64_t data);

/* True if |p| has an attached tracer. */
[[nodiscard]] bool is_traced(const Process* p);

/* ptrace access rule: CAP_SYS_PTRACE, or same real/effective/saved
 * uid/gid on a dumpable target. Also gates pidfd_getfd. */
[[nodiscard]] bool may_attach(Process* tracer, Process* target);

/* Individual ATTACH relationships are owned by the waiting process. A
 * stopped task may still have a live sleep timer or I/O subscription. */
[[nodiscard]] uint32_t poll_wait(Process* tracer, uint32_t tid, int& status,
                                 bool& attached);
void detach_all(Process* tracer);
void before_thread_exit(int code);
void thread_exit(Thread* t, int status);
[[nodiscard]] bool stop_pending(Thread* t, TrapFrame* tf);
[[nodiscard]] bool signal_stop(Thread* t, int sig);
/* Re-resolve the tracee after a remote file fault, before touching target. */
[[nodiscard]] bool owns_stop(uint32_t tid, const Process* target);
[[nodiscard]] uint32_t tracer_pid(const Thread* t);
inline constexpr int64_t kRetryWait = -0x10000;

/* After successful clone: maybe auto-attach child and stop parent. */
[[nodiscard]] KResult<int64_t> maybe_fork_event(Process* parent, Process* child,
                                                uint64_t clone_flags,
                                                int64_t child_pid);

/* After successful exec image swap: maybe stop for TRACEEXEC. */
[[nodiscard]] bool maybe_exec_event(Process* p);

/* Before becoming zombie: maybe stop for TRACEEXIT (returns true → defer exit).
 * |wait_status| is the waitpid-layout status the child will report. */
[[nodiscard]] bool maybe_exit_event(Process* p, int wait_status);

/* Hardware fault in a traced process: stop with |sig| and leave the PC on the
 * faulting instruction. False when the process is not traced, or when the
 * tracer already passed |sig| on, so the caller delivers it. */
[[nodiscard]] bool on_fault(TrapFrame* tf, int sig);

/* Soft-step exception from EL0: stop with SIGTRAP. */
void on_soft_step(TrapFrame* tf);

/* EL0 brk. A traced task stops with SIGTRAP and the PC still on the
 * instruction. An untraced brk is left for the fatal-fault path. */
void on_breakpoint(TrapFrame* tf);

/* Apply / clear single-step on this CPU for the thread about to run. */
void apply_thread_debug(Thread* t);

/* Wake tracer blocked in waitpid for a ptrace stop (status already encoded). */
bool wake_tracer(Process* tracee, int status);

/* Ptrace-aware stop (signal or event). |event| 0 => plain signal stop.
 * |stop_all| parks every other thread. Syscall stops pass false so a
 * sleep in another thread is left alone. */
void stop_for_tracer(Process* p, int sig, int event, uint64_t eventmsg,
                     bool stop_all = true);

/* Syscall-entry stop for a traced task with PTRACE_SYSCALL armed.
 * True: stop again on the way back to user mode. */
[[nodiscard]] bool syscall_enter();

/* Matching exit stop. The trap frame's x0 is already the return value. */
void syscall_exit();

}  // namespace Ptrace
