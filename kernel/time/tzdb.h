#pragma once

#include <stdint.h>

/* One of the DAVEOS_SYS_TZDB_* calls. Returns a syscall result (0 or -errno). */
[[nodiscard]] int64_t tzdb_syscall(uint64_t nr, int64_t a0, int64_t a1,
                                   int64_t a2, int64_t a3);
