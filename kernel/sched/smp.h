#pragma once

#include <stdint.h>

struct CpuLocal;

/* Bring CPUs 1..daveos.ncpu-1 online. Failures leave the machine UP. */
void smp_bringup();

/*
 * Arch hook: start CPU |index| at secondary entry, with |cpu| as its per-CPU
 * block and |idle_top| as its initial kernel stack. Returns 0 when the
 * firmware accepted the request.
 */
int64_t smp_start_cpu(uint32_t index, CpuLocal* cpu, uintptr_t idle_top);

/*
 * Portable half of a secondary CPU's start, called by the arch entry once the
 * arch has set up its MMU, exceptions and FP. Enters the idle loop.
 */
void smp_secondary_main(CpuLocal* cpu);

/* Arch entry for a secondary CPU, reached with the MMU off (smp.S). */
extern "C" void secondary_entry();
