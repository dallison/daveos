#pragma once

#include <stddef.h>
#include <stdint.h>

struct Thread;

/*
 * Cheap global kernel profile counters for spotting where guest time goes
 * (virtio-blk busy-wait, syscalls, EL0 faults).  syscall_ns is on-CPU time
 * inside EL0 SVC dispatch; blocked waits are excluded.  Read/reset via
 * /proc/kprof; /bin/time prints deltas around a command.
 */
struct KProfSnap {
  uint64_t blk_wait_ns = 0;
  uint64_t blk_reqs = 0;
  uint64_t blk_bytes = 0;
  uint64_t syscall_ns = 0;
  uint64_t syscall_count = 0;
  uint64_t syscall_max_ns = 0;
  uint64_t fault_ns = 0;
  uint64_t fault_count = 0;
  uint64_t fault_max_ns = 0;
  uint64_t ctxt_ns = 0;
  uint64_t ctxt_count = 0;
  uint64_t ctxt_max_ns = 0;
};

/* Linux aarch64 NRs fit in a small table; DaveOS-only calls are bucketed. */
inline constexpr size_t KPROF_SYS_NR_SLOTS = 512;

namespace KProf {

void add_blk_wait_ns(uint64_t ns);
void add_blk_req(uint64_t bytes);
void add_syscall(uint64_t nr, uint64_t ns);
void add_fault_ns(uint64_t ns);
void add_ctxt_ns(uint64_t ns);

/* On-CPU syscall accounting. begin/end bracket EL0 SVC dispatch; pause/resume
 * run from the scheduler so blocked time is excluded from syscall_ns. */
void syscall_begin(::Thread* t, uint64_t nr);
void syscall_end(::Thread* t);
void syscall_pause(::Thread* t);
void syscall_resume(::Thread* t);

[[nodiscard]] KProfSnap snapshot();
void reset();

/* Format text for /proc/kprof; returns bytes written excluding NUL. */
size_t format(char* buf, size_t buflen);

}  // namespace KProf
