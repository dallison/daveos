#pragma once

#include <stdint.h>

/*
 * Arch-private per-CPU state, embedded in CpuLocal (kernel/sched/thread.h).
 * Portable code never reads these fields; arch code reaches them through
 * this_cpu()->arch (or g_cpus[i].arch for /proc/cpuinfo).
 */
struct CpuArchState {
  /* GICv3 redistributor RD frame for this CPU; 0 until init_cpu() finds it. */
  uintptr_t gicr = 0;
  uint64_t sgi_target = 0; /* ICC_SGI1R affinity and target list, no INTID */

  /* Identification registers, read on this CPU by cpu_identify(). */
  uint64_t midr = 0;
  uint64_t id_aa64pfr0 = 0;
  uint64_t id_aa64pfr1 = 0;
  uint64_t id_aa64isar0 = 0;
  uint64_t id_aa64isar1 = 0;
  uint64_t id_aa64mmfr1 = 0; /* PAN is bits [23:20] */

  /* PMU: 64-bit totals accumulated from 32-bit hardware counters. */
  uint32_t pmu_ok = 0;
  uint32_t pmu_n = 0;
  uint32_t pmu_last_cyc = 0;
  uint32_t pmu_last_inst = 0;
  uint32_t pmu_last_l1d = 0;
  uint32_t pmu_last_l2d = 0;
  uint32_t pmu_last_tlb = 0;
  uint64_t pmu_cycles = 0;
  uint64_t pmu_inst = 0;
  uint64_t pmu_l1d_refill = 0;
  uint64_t pmu_l2d_refill = 0;
  uint64_t pmu_tlb_refill = 0;
};
