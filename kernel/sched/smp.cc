#include "smp.h"

#include "board.h"
#include "cmdline.h"
#include "cpu.h"
#include "intc.h"
#include "thread.h"
#include "timer.h"

#include <stdio.h>
#include <string.h>

namespace {

uint32_t parse_ncpu() {
  const char* v = Cmdline::value("daveos.ncpu");
  if (v != nullptr && v[0] >= '0' && v[0] <= '9') {
    uint32_t n = 0;
    for (const char* p = v; *p >= '0' && *p <= '9'; p++) {
      n = n * 10u + static_cast<uint32_t>(*p - '0');
      if (n > kMaxCpus) {
        return kMaxCpus;
      }
    }
    if (n >= 1) {
      return n;
    }
  }
  uint32_t from_fdt = smp_fdt_cpu_count();
  return from_fdt < 1 ? 1u : from_fdt;
}

}  // namespace

void smp_secondary_main(CpuLocal* cpu) {
  /* Bring up local GIC/timer first, then publish online before any printf
   * so the boot CPU is not stuck holding the console lock. */
  scheduler.init_idle_cpu(cpu);
  Intc::init_cpu();
  Intc::enable_irq(BOARD_IRQ_TIMER);
  timer.init_cpu();
  timer_enable_el0_pct();
  cpu_memory_barrier();
  cpu->online = 1;
  cpu_send_event();
  while (scheduler.started_flag() == 0) {
    cpu_wait_for_event();
  }
  scheduler.enter_idle();
}

void smp_bringup() {
  g_cpus[0].index = 0;
  g_cpus[0].online = 1;
  g_cpu_count = 1;
  uint32_t want = parse_ncpu();
  uint32_t ipi_lim = Intc::ipi_cpu_limit();
  if (want > ipi_lim) {
    printf("smp: clamp want %u -> ipi_cpu_limit %u\n", want, ipi_lim);
    want = ipi_lim;
  }
  if (want <= 1) {
    printf("smp: 1 cpu\n");
    return;
  }

  uint64_t freq = timer_get_freq();
  if (freq == 0) {
    freq = 1;
  }
  for (uint32_t i = 1; i < want; i++) {
    CpuLocal* cpu = &g_cpus[i];
    cpu->index = i;
    cpu->online = 0;
    uintptr_t top =
        reinterpret_cast<uintptr_t>(&g_idle_stacks[i][THREAD_KSTACK_SIZE]);
    top &= ~uintptr_t{0xf};
    int64_t rc = smp_start_cpu(i, cpu, top);
    if (rc != 0) {
      printf("smp: cpu %u start failed %lld\n", i, static_cast<long long>(rc));
      break;
    }
    uint64_t deadline = timer_get_count() + freq * 2u;
    while (cpu->online == 0) {
      if (timer_get_count() > deadline) {
        printf("smp: cpu %u did not come online (timeout)\n", i);
        rc = -1;
        break;
      }
      cpu_relax();
    }
    if (rc != 0) {
      break;
    }
    g_cpu_count = i + 1;
  }
  printf("smp: %u cpus\n", g_cpu_count);
}
