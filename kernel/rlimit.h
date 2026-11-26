#pragma once

#include "daveos_syscalls.h"
#include "vfs.h"
#include "vmm.h"

#include <cstddef>
#include <cstdint>

/* Fill |out| with boot-time defaults for a new process. */
inline void rlimit_defaults(DaveOsRlimit out[DAVEOS_RLIMIT_NLIMITS]) {
  for (int i = 0; i < DAVEOS_RLIMIT_NLIMITS; i++) {
    out[i].soft = DAVEOS_RLIM_INFINITY;
    out[i].hard = DAVEOS_RLIM_INFINITY;
  }
  out[DAVEOS_RLIMIT_CORE].soft = 0;
  out[DAVEOS_RLIMIT_CORE].hard = 0;
  out[DAVEOS_RLIMIT_STACK].soft = USER_STACK_MAX;
  out[DAVEOS_RLIMIT_STACK].hard = USER_STACK_MAX;
  out[DAVEOS_RLIMIT_NPROC].soft = DAVEOS_RLIMIT_NPROC_MAX;
  out[DAVEOS_RLIMIT_NPROC].hard = DAVEOS_RLIMIT_NPROC_MAX;
  out[DAVEOS_RLIMIT_NOFILE].soft = VFS_MAX_FDS;
  out[DAVEOS_RLIMIT_NOFILE].hard = VFS_MAX_FDS;
}

/* Absolute ceiling for a resource hard limit (cannot raise above this). */
inline uint64_t rlimit_ceiling(int resource) {
  switch (resource) {
    case DAVEOS_RLIMIT_NOFILE:
      return VFS_MAX_FDS;
    case DAVEOS_RLIMIT_NPROC:
      return DAVEOS_RLIMIT_NPROC_MAX;
    case DAVEOS_RLIMIT_STACK:
      return USER_STACK_MAX;
    default:
      return DAVEOS_RLIM_INFINITY;
  }
}
