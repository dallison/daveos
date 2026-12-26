#include "thread.h"

extern "C" {
CpuLocal g_cpus[kMaxCpus];
uint32_t g_cpu_count = 1;
uint8_t* g_idle_stacks[kMaxCpus];
alignas(16) uint8_t g_panic_stacks[kMaxCpus][THREAD_PANIC_STACK_SIZE];
}

uint64_t cpu_online_mask() {
  uint64_t mask = 0;
  uint32_t n = g_cpu_count;
  if (n > kMaxCpus) {
    n = kMaxCpus;
  }
  for (uint32_t i = 0; i < n; i++) {
    if (g_cpus[i].online) {
      mask |= 1ull << i;
    }
  }
  if (mask == 0) {
    mask = 1ull;
  }
  return mask;
}
