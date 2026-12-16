#pragma once

#include <stdint.h>

/*
 * Privileged Access Never.
 *
 * Hardware (FEAT_PAN): PSTATE.PAN stays set in the kernel, so a load or
 * store of an EL0-accessible page faults. SCTLR_EL1.SPAN is clear, so
 * exception entry sets PAN again. Kernel returns put the bit back in SPSR.
 *
 * Software (no FEAT_PAN, Cortex-A72 and other v8.0): user leaves are
 * non-global. While the CPU is in the kernel, TTBR0 is an empty root with
 * ASID 0, so every user virtual address faults. The process root is installed
 * with ASID 1 only on the return to EL0. No TLB invalidation is required for
 * that pair of switches; process switches still drop the old ASID.
 *
 * g_pan_mode: 0 until cpu_pan_init, 1 hardware, 2 software.
 * g_pan_spsr_bit: SPSR.PAN (bit 22) when hardware PAN is on, else 0.
 * g_pan_ttbr0[cpu]: TTBR0 value to install on the next return to EL0.
 */
inline constexpr uint64_t kPanUserAsid = uint64_t{1} << 56;

extern "C" {
extern uint32_t g_pan_mode;
extern uint64_t g_pan_spsr_bit;
extern uint64_t g_pan_empty_ttbr0;
extern uint64_t g_pan_ttbr0[];
}
