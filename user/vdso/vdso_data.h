#pragma once

#include <stdint.h>

/*
 * Shared with the kernel vvar page (USER_VVAR_BASE). Layout must match
 * kernel/boot/vdso.h :: DaveOsVdsoData.
 */
#define DAVEOS_VDSO_VVAR_BASE UINT64_C(0x88003000)

struct daveos_vdso_data {
  uint64_t seq; /* odd while updating; even = stable */
  uint64_t freq;
  int64_t wall_offset_ns;
  uint64_t mono_res_ns;
};

#define DAVEOS_VDSO_CLOCK_REALTIME 0
#define DAVEOS_VDSO_CLOCK_MONOTONIC 1
