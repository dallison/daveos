// AArch64 implementations of the portable CPU primitives declared in
// kernel/cpu.h. Everything that touches an AArch64 system register or
// instruction lives here; code under kernel/ uses only the portable names.

#include "cpu.h"

#include <stdint.h>

/* MDSCR_EL1 (monitor debug). Written by the EL0 single-step path only. */
#define MDSCR_EL1_SS (UINT64_C(1) << 0)
#define MDSCR_EL1_MDE (UINT64_C(1) << 15)

extern "C" {

void cpu_relax(void) { __asm__ volatile("yield" : : : "memory"); }

void cpu_wait_for_event(void) { __asm__ volatile("wfe" : : : "memory"); }

void cpu_send_event(void) { __asm__ volatile("dsb sy; sev" : : : "memory"); }

void cpu_enable_fpu(void) {
  uint64_t cpacr = 0;
  __asm__ volatile("mrs %0, cpacr_el1" : "=r"(cpacr));
  cpacr |= 3ull << 20; /* CPACR_EL1.FPEN = 0b11: no FP/SIMD trap at EL0/EL1 */
  __asm__ volatile("msr cpacr_el1, %0; isb" : : "r"(cpacr));
}

void cpu_tlb_invalidate_va(uintptr_t va) {
  uint64_t page = va >> 12;
  __asm__ __volatile__(
      "dsb ishst\n\t"
      "tlbi vale1is, %0\n\t"
      "dsb ish\n\t"
      "isb"
      :
      : "r"(page)
      : "memory");
}

void cpu_tlb_invalidate_all(void) {
  __asm__ __volatile__(
      "dsb ishst\n\t"
      "tlbi vmalle1is\n\t"
      "dsb ish\n\t"
      "isb"
      :
      :
      : "memory");
}

void cpu_single_step_arm(bool armed) {
  /* KDE (bit 13) is deliberately not set: it enables EL1 debug exceptions, so
   * the kernel itself would take a software-step exception on the next
   * instruction after SS is armed. Only EL0 needs stepping. */
  uint64_t mdscr = 0;
  __asm__ volatile("mrs %0, S2_0_C0_C2_2" : "=r"(mdscr));
  if (armed) {
    mdscr |= MDSCR_EL1_MDE | MDSCR_EL1_SS;
  } else {
    mdscr &= ~MDSCR_EL1_SS;
  }
  __asm__ volatile("msr S2_0_C0_C2_2, %0; isb" : : "r"(mdscr));
}

const char* cpu_arch_name(void) { return "aarch64"; }

const char* cpu_info_fields(void) {
  return "model name\t: DaveOS aarch64\n"
         "BogoMIPS\t: 100.00\n"
         "Features\t: fp asimd\n"
         "CPU implementer\t: 0x41\n"
         "CPU architecture: 8\n"
         "CPU variant\t: 0x0\n"
         "CPU part\t: 0xd08\n"
         "CPU revision\t: 0\n\n";
}

}  // extern "C"
