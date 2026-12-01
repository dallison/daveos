#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * Cheap global kernel profile counters for spotting where guest time goes
 * (virtio-blk busy-wait, syscalls, EL0 faults).  Read/reset via /proc/kprof;
 * /bin/time prints deltas around a command.
 */
struct KProfSnap {
  uint64_t blk_wait_ns = 0;
  uint64_t blk_reqs = 0;
  uint64_t blk_bytes = 0;
  uint64_t syscall_ns = 0;
  uint64_t syscall_count = 0;
  uint64_t fault_ns = 0;
  uint64_t fault_count = 0;
};

/* Linux aarch64 NRs fit in a small table; DaveOS-only calls are bucketed. */
inline constexpr size_t KPROF_SYS_NR_SLOTS = 512;

namespace KProf {

void add_blk_wait_ns(uint64_t ns);
void add_blk_req(uint64_t bytes);
void add_syscall(uint64_t nr, uint64_t ns);
void add_fault_ns(uint64_t ns);

[[nodiscard]] KProfSnap snapshot();
void reset();

/* Format text for /proc/kprof; returns bytes written excluding NUL. */
size_t format(char* buf, size_t buflen);

}  // namespace KProf
