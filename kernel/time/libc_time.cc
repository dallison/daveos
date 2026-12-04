/*
 * Strong overrides for libc's weak __daveos_host_* stubs. The kernel links
 * libcdaveos.a; without these, clock_gettime/time would issue guest SVCs.
 */
#include "timer.h"

#include <sys/time.h>
#include <time.h>

#include <cstdint>

namespace {

int fill_timespec(uint64_t ns, struct timespec* tp) {
  if (tp == nullptr) {
    return -14; /* EFAULT */
  }
  tp->tv_sec = static_cast<time_t>(ns / 1000000000ull);
  tp->tv_nsec = static_cast<long>(ns % 1000000000ull);
  return 0;
}

}  // namespace

extern "C" int __daveos_host_clock_gettime(clockid_t clock_id,
                                           struct timespec* tp) {
  uint64_t ns = 0;
  if (clock_id == CLOCK_REALTIME) {
    ns = timer.realtime_ns();
  } else if (clock_id == CLOCK_MONOTONIC) {
    ns = timer.monotonic_ns();
  } else {
    return -22; /* EINVAL */
  }
  return fill_timespec(ns, tp);
}

extern "C" int __daveos_host_gettimeofday(struct timeval* tv, void* tz) {
  (void)tz;
  if (tv == nullptr) {
    return -14;
  }
  uint64_t ns = timer.realtime_ns();
  tv->tv_sec = static_cast<time_t>(ns / 1000000000ull);
  tv->tv_usec = static_cast<long>((ns % 1000000000ull) / 1000ull);
  return 0;
}

extern "C" int __daveos_host_clock_getres(clockid_t clock_id,
                                          struct timespec* res) {
  if (clock_id != CLOCK_REALTIME && clock_id != CLOCK_MONOTONIC) {
    return -22;
  }
  if (res == nullptr) {
    return 0;
  }
  uint64_t freq = timer.freq();
  if (freq == 0) {
    freq = 1;
  }
  uint64_t res_ns = 1000000000ull / freq;
  if (res_ns == 0) {
    res_ns = 1;
  }
  res->tv_sec = 0;
  res->tv_nsec = static_cast<long>(res_ns);
  return 0;
}
