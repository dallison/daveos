#pragma once

#include <stdint.h>

/* Private interface between the kernel and ld-daveos. x0 = output buffer,
 * x1 = sizeof(buffer), x2 = nonzero on the final snapshot. Counters cover
 * just this exec's deferred text, including kernel copyin and read-ahead. */
#define DAVEOS_SYS_EXEC_PROFILE (DAVEOS_SYS_BASE + 70)

/* x0 = output buffer, x1 = capacity. Copies a DaveOsExecTouchmap header
 * followed by a page bitmap (bit i => page map_start+i*PAGE_SIZE was filled).
 * Returns the number of bytes copied, or -errno. */
#define DAVEOS_SYS_EXEC_TOUCHMAP (DAVEOS_SYS_BASE + 71)

struct DaveOsExecProfile {
  uint64_t fills;
  uint64_t bytes;
  uint64_t fill_ns; /* inclusive of allocation, filesystem read and mapping */
  uint64_t alloc_ns;
  uint64_t read_ns;
  uint64_t cache_hits;   /* ext4 data blocks served from memory */
  uint64_t cache_misses; /* ext4 data blocks read from the device */
};

struct DaveOsExecTouchmap {
  uint64_t map_start;
  uint64_t map_end;
  uint64_t npages;
  uint64_t nbytes; /* size of the bitmap that follows this header */
};
