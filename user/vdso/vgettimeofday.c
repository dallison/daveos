#include "vdso_data.h"

#include <stddef.h>
#include <stdint.h>

struct timespec {
  int64_t tv_sec;
  int64_t tv_nsec;
};

struct timeval {
  int64_t tv_sec;
  int64_t tv_usec;
};

static inline uint64_t cntpct(void) {
  uint64_t v;
  __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
  return v;
}

static inline uint64_t cnt_to_ns(uint64_t cnt, uint64_t freq) {
  uint64_t sec = cnt / freq;
  uint64_t rem = cnt % freq;
  return sec * 1000000000ull + (rem * 1000000000ull) / freq;
}

static int read_time_ns(int clockid, uint64_t* out_ns) {
  const volatile struct daveos_vdso_data* vd =
      (const volatile struct daveos_vdso_data*)(uintptr_t)DAVEOS_VDSO_VVAR_BASE;
  for (;;) {
    uint64_t seq = vd->seq;
    if ((seq & 1u) != 0) {
      continue;
    }
    /* Acquire: reads of fields must not reorder before seq. */
    uint64_t freq = vd->freq;
    int64_t wall = vd->wall_offset_ns;
    if (vd->seq != seq) {
      continue;
    }
    if (freq == 0) {
      return -22; /* EINVAL */
    }
    uint64_t mono = cnt_to_ns(cntpct(), freq);
    if (clockid == DAVEOS_VDSO_CLOCK_MONOTONIC) {
      *out_ns = mono;
      return 0;
    }
    if (clockid == DAVEOS_VDSO_CLOCK_REALTIME) {
      int64_t wall_ns = (int64_t)mono + wall;
      if (wall_ns < 0) {
        wall_ns = 0;
      }
      *out_ns = (uint64_t)wall_ns;
      return 0;
    }
    return -22;
  }
}

int __kernel_clock_gettime(int clockid, struct timespec* tp) {
  if (tp == 0) {
    return -14; /* EFAULT */
  }
  uint64_t ns = 0;
  int rc = read_time_ns(clockid, &ns);
  if (rc != 0) {
    return rc;
  }
  tp->tv_sec = (int64_t)(ns / 1000000000ull);
  tp->tv_nsec = (int64_t)(ns % 1000000000ull);
  return 0;
}

int __kernel_gettimeofday(struct timeval* tv, void* tz) {
  (void)tz;
  if (tv == 0) {
    return -14;
  }
  uint64_t ns = 0;
  int rc = read_time_ns(DAVEOS_VDSO_CLOCK_REALTIME, &ns);
  if (rc != 0) {
    return rc;
  }
  tv->tv_sec = (int64_t)(ns / 1000000000ull);
  tv->tv_usec = (int64_t)((ns % 1000000000ull) / 1000ull);
  return 0;
}

int __kernel_clock_getres(int clockid, struct timespec* res) {
  if (clockid != DAVEOS_VDSO_CLOCK_REALTIME &&
      clockid != DAVEOS_VDSO_CLOCK_MONOTONIC) {
    return -22;
  }
  if (res == 0) {
    return 0;
  }
  const volatile struct daveos_vdso_data* vd =
      (const volatile struct daveos_vdso_data*)(uintptr_t)DAVEOS_VDSO_VVAR_BASE;
  uint64_t r = 1;
  for (;;) {
    uint64_t seq = vd->seq;
    if ((seq & 1u) != 0) {
      continue;
    }
    r = vd->mono_res_ns;
    if (vd->seq == seq) {
      break;
    }
  }
  if (r == 0) {
    r = 1;
  }
  res->tv_sec = 0;
  res->tv_nsec = (int64_t)r;
  return 0;
}
