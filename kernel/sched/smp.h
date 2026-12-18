#pragma once

#include <stdint.h>

struct CpuLocal;

/* Bring CPUs 1..N-1 online. Failures leave the machine UP.
 * N is daveos.ncpu= when set, otherwise the FDT /cpus count (Pi 4 = 4). */
void smp_bringup();

/*
 * Arch hook: start CPU |index| at secondary entry, with |cpu| as its per-CPU
 * block and |idle_top| as its initial kernel stack. Returns 0 when the
 * firmware accepted the request. Uses spin-table when the FDT advertises
 * cpu-release-addr, otherwise PSCI CPU_ON.
 */
int64_t smp_start_cpu(uint32_t index, CpuLocal* cpu, uintptr_t idle_top);

/* Number of /cpus/cpu@* nodes found in the boot DTB (at least 1). */
[[nodiscard]] uint32_t smp_fdt_cpu_count();

/*
 * Portable half of a secondary CPU's start, called by the arch entry once the
 * arch has set up its MMU, exceptions and FP. Enters the idle loop.
 */
void smp_secondary_main(CpuLocal* cpu);

/* Arch entry for a secondary CPU, reached with the MMU off (smp.S). */
extern "C" void secondary_entry();
