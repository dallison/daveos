#pragma once

#include "kresult.h"
#include "thread.h"
#include "vmm.h"

#include <stddef.h>
#include <stdint.h>

class Process;

/*
 * In-process user threads: TLS, trampoline page, create/join/detach/exit,
 * and futex-like ADDR_WAIT / ADDR_WAKE.
 *
 * map_tramp / alloc_tls are arch-specific (see arch/<cpu>/uthread.cc).
 */
namespace UThread {

/* Map the shared RX worker trampoline into |as| (arch). */
[[nodiscard]] KStatus map_tramp(AddrSpace& as);

/* Allocate/init TLS for |p|; TP base in |tp_out| (arch). */
[[nodiscard]] KStatus alloc_tls(Process* p, uintptr_t* base_out, size_t* size_out,
                                uint64_t* tp_out);

/* Release user stack / TLS mappings owned by |t| (not the TCB itself). */
void free_user_resources(Thread* t);

/* Link |t| onto |p|'s thread list as main or worker. */
void link(Process* p, Thread* t, bool is_main);

/* Unlink |t| from |p|; does not free the TCB. */
void unlink(Process* p, Thread* t);

/* Mark exited; wake joiner or reap if detached. May free TCB. */
void finish_exit(Thread* t);

/* Kill every EL0 thread in |p| except |keep| (nullable). Used by exit/exec. */
void kill_others(Process* p, Thread* keep);

/* True when |p| still has a thread besides |keep| that has not left its CPU. */
[[nodiscard]] bool others_remain(Process* p, Thread* keep);

/* If the current thread was asked to exit, finish it. True when it did. */
[[nodiscard]] bool exit_if_requested();

}  // namespace UThread
