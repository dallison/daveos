#include "kprof.h"

#include <stdio.h>

namespace {

KProfSnap g_counters{};

}  // namespace

namespace KProf {

void add_blk_wait_ns(uint64_t ns) { g_counters.blk_wait_ns += ns; }

void add_blk_req(uint64_t bytes) {
  g_counters.blk_reqs += 1;
  g_counters.blk_bytes += bytes;
}

void add_syscall_ns(uint64_t ns) {
  g_counters.syscall_ns += ns;
  g_counters.syscall_count += 1;
}

void add_fault_ns(uint64_t ns) {
  g_counters.fault_ns += ns;
  g_counters.fault_count += 1;
}

KProfSnap snapshot() { return g_counters; }

void reset() { g_counters = KProfSnap{}; }

size_t format(char* buf, size_t buflen) {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  KProfSnap s = g_counters;
  int n = snprintf(
      buf, buflen,
      "blk_wait_ns %llu\n"
      "blk_reqs %llu\n"
      "blk_bytes %llu\n"
      "syscall_ns %llu\n"
      "syscall_count %llu\n"
      "fault_ns %llu\n"
      "fault_count %llu\n"
      "# write \"reset\" to clear\n",
      static_cast<unsigned long long>(s.blk_wait_ns),
      static_cast<unsigned long long>(s.blk_reqs),
      static_cast<unsigned long long>(s.blk_bytes),
      static_cast<unsigned long long>(s.syscall_ns),
      static_cast<unsigned long long>(s.syscall_count),
      static_cast<unsigned long long>(s.fault_ns),
      static_cast<unsigned long long>(s.fault_count));
  if (n < 0) {
    return 0;
  }
  if (static_cast<size_t>(n) >= buflen) {
    buf[buflen - 1] = '\0';
    return buflen - 1;
  }
  return static_cast<size_t>(n);
}

}  // namespace KProf
