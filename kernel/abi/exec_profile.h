#pragma once

#include <stdint.h>

/* Private interface between the kernel and ld-daveos. x0 = output buffer,
 * x1 = sizeof(buffer), x2 = nonzero on the final snapshot. Counters cover
 * just this exec's deferred text, including kernel copyin and read-ahead. */
#define DAVEOS_SYS_EXEC_PROFILE (DAVEOS_SYS_BASE + 70)

struct DaveOsExecProfile {
  uint64_t fills;
  uint64_t bytes;
  uint64_t fill_ns; /* inclusive of allocation, filesystem read and mapping */
  uint64_t alloc_ns;
  uint64_t read_ns;
  uint64_t cache_hits;   /* ext4 data blocks served from memory */
  uint64_t cache_misses; /* ext4 data blocks read from the device */
};
