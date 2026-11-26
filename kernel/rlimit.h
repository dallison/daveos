#pragma once

#include "daveos_syscalls.h"
#include "vfs.h"
#include "vmm.h"

#include <cstddef>
#include <cstdint>

/* Fill |out| with boot-time defaults. |nproc_max| is the system pid_max. */
inline void rlimit_defaults(DaveOsRlimit out[DAVEOS_RLIMIT_NLIMITS],
                            uint64_t nproc_max) {
  for (int i = 0; i < DAVEOS_RLIMIT_NLIMITS; i++) {
    out[i].soft = DAVEOS_RLIM_INFINITY;
    out[i].hard = DAVEOS_RLIM_INFINITY;
  }
  out[DAVEOS_RLIMIT_CORE].soft = 0;
  out[DAVEOS_RLIMIT_CORE].hard = 0;
  out[DAVEOS_RLIMIT_STACK].soft = USER_STACK_MAX;
  out[DAVEOS_RLIMIT_STACK].hard = USER_STACK_MAX;
  out[DAVEOS_RLIMIT_NPROC].soft = nproc_max;
  out[DAVEOS_RLIMIT_NPROC].hard = nproc_max;
  out[DAVEOS_RLIMIT_NOFILE].soft = VFS_MAX_FDS;
  out[DAVEOS_RLIMIT_NOFILE].hard = VFS_MAX_FDS;
}

/* Absolute ceiling for a resource hard limit (cannot raise above this). */
inline uint64_t rlimit_ceiling(int resource, uint64_t nproc_max) {
  switch (resource) {
    case DAVEOS_RLIMIT_NOFILE:
      return VFS_MAX_FDS;
    case DAVEOS_RLIMIT_NPROC:
      return nproc_max;
    case DAVEOS_RLIMIT_STACK:
      return USER_STACK_MAX;
    default:
      return DAVEOS_RLIM_INFINITY;
  }
}
