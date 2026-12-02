#pragma once

#include <stdint.h>

/* PSCI CPU_ON for CPUs 1..daveos.ncpu-1. Failures leave the machine UP. */
void smp_bringup();

/* Physical entry. x0 is unused; the mailbox names the CpuLocal. */
extern "C" void secondary_entry();
