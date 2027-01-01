// AArch64 implementations of the portable CPU primitives declared in
// kernel/sched/cpu.h. Everything that touches an AArch64 system register or
// instruction lives here; code under kernel/ uses only the portable names.

#include "cpu.h"
#include "pan.h"
#include "thread.h"

#include <stdint.h>
#include <stdio.h>

/* MDSCR_EL1 (monitor debug). Written by the EL0 single-step path only. */
#define MDSCR_EL1_SS (UINT64_C(1) << 0)
#define MDSCR_EL1_MDE (UINT64_C(1) << 15)

namespace {
uint64_t g_tlb_shootdowns = 0;

uint32_t pmu_delta(uint32_t now, uint32_t* last) {
  uint32_t d = now - *last;
  *last = now;
  return d;
}

uint32_t pmu_read_cycle32() {
  uint64_t v = 0;
  __asm__ volatile("mrs %0, pmccntr_el0" : "=r"(v));
  return static_cast<uint32_t>(v);
}

uint32_t pmu_read_event32(uint32_t idx) {
  __asm__ volatile("msr pmselr_el0, %0; isb" : : "r"(static_cast<uint64_t>(idx)));
  uint64_t v = 0;
  __asm__ volatile("mrs %0, pmxevcntr_el0" : "=r"(v));
  return static_cast<uint32_t>(v);
}

void pmu_set_event(uint32_t idx, uint32_t event) {
  __asm__ volatile("msr pmselr_el0, %0; isb" : : "r"(static_cast<uint64_t>(idx)));
  __asm__ volatile("msr pmxevtyper_el0, %0" : : "r"(static_cast<uint64_t>(event)));
}

}  // namespace

extern "C" {

void cpu_relax(void) { __asm__ volatile("yield" : : : "memory"); }

void cpu_wait_for_event(void) { __asm__ volatile("wfe" : : : "memory"); }

uint64_t cpu_get_sp(void) {
  uint64_t sp = 0;
  __asm__ volatile("mov %0, sp" : "=r"(sp));
  return sp;
}

[[noreturn]] void cpu_undefined_instruction(void) {
  __asm__ volatile("udf #0");
  __builtin_unreachable();
}

void cpu_send_event(void) { __asm__ volatile("dsb sy; sev" : : : "memory"); }

void cpu_enable_fpu(void) {
  uint64_t cpacr = 0;
  __asm__ volatile("mrs %0, cpacr_el1" : "=r"(cpacr));
  cpacr |= 3ull << 20; /* CPACR_EL1.FPEN = 0b11: no FP/SIMD trap at EL0/EL1 */
  __asm__ volatile("msr cpacr_el1, %0; isb" : : "r"(cpacr));
}

void cpu_tlb_invalidate_va(uintptr_t va) {
  uint64_t page = (va >> 12) & ((uint64_t{1} << 44) - 1u);
  g_tlb_shootdowns += 1;
  __asm__ __volatile__(
      "dsb ishst\n\t"
      "tlbi vaale1is, %0\n\t"
      "dsb ish\n\t"
      "isb"
      :
      : "r"(page)
      : "memory");
}

void cpu_tlb_invalidate_all(void) {
  g_tlb_shootdowns += 1;
  __asm__ __volatile__(
      "dsb ishst\n\t"
      "tlbi vmalle1is\n\t"
      "dsb ish\n\t"
      "isb"
      :
      :
      : "memory");
}

uint64_t cpu_tlb_shootdowns(void) { return g_tlb_shootdowns; }

void cpu_tlb_shootdowns_reset(void) { g_tlb_shootdowns = 0; }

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

void cpu_identify(uint32_t index) {
  if (index >= kMaxCpus) {
    return;
  }
  CpuArchState& s = g_cpus[index].arch;
  uint64_t v = 0;
  __asm__ volatile("mrs %0, midr_el1" : "=r"(v));
  s.midr = v;
  __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(v));
  s.id_aa64pfr0 = v;
  __asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(v));
  s.id_aa64pfr1 = v;
  __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(v));
  s.id_aa64isar0 = v;
  __asm__ volatile("mrs %0, id_aa64isar1_el1" : "=r"(v));
  s.id_aa64isar1 = v;
  __asm__ volatile("mrs %0, id_aa64mmfr1_el1" : "=r"(v));
  s.id_aa64mmfr1 = v;
#ifdef DAVEOS_BOARD_RPI4
  if (index == 0) {
    /* Read back the active EL1 settings, not the boot-time requested bits.
     * Kernel RAM and EL0 pages both use MAIR index 1, MMIO uses index 0. */
    uint64_t control, attributes;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(control));
    __asm__ volatile("mrs %0, mair_el1" : "=r"(attributes));
    printf("cpu: MMU=%s I-cache=%s D-cache=%s MAIR=%#lx\n",
           control & 1 ? "on" : "off", control & (1u << 12) ? "on" : "off",
           control & 4 ? "on" : "off", (unsigned long)attributes);
  }
#endif
}

}  // extern "C"

namespace {

/* A feature is present when its 4-bit ID field is at least |min|. 0xf means
 * "not implemented" in every ID_AA64 field read here. */
struct FeatureBit {
  const char* name;
  uint64_t CpuArchState::*reg;
  unsigned shift;
  unsigned min;
};

/* Linux names, from the architected ID register field layout. */
constexpr FeatureBit kFeatures[] = {
    {"fp", &CpuArchState::id_aa64pfr0, 16, 0},
    {"asimd", &CpuArchState::id_aa64pfr0, 20, 0},
    {"fphp", &CpuArchState::id_aa64pfr0, 16, 1},
    {"asimdhp", &CpuArchState::id_aa64pfr0, 20, 1},
    {"sve", &CpuArchState::id_aa64pfr0, 32, 1},
    {"aes", &CpuArchState::id_aa64isar0, 4, 1},
    {"pmull", &CpuArchState::id_aa64isar0, 4, 2},
    {"sha1", &CpuArchState::id_aa64isar0, 8, 1},
    {"sha2", &CpuArchState::id_aa64isar0, 12, 1},
    {"sha512", &CpuArchState::id_aa64isar0, 12, 2},
    {"crc32", &CpuArchState::id_aa64isar0, 16, 1},
    {"atomics", &CpuArchState::id_aa64isar0, 20, 2},
    {"asimdrdm", &CpuArchState::id_aa64isar0, 28, 1},
    {"sha3", &CpuArchState::id_aa64isar0, 32, 1},
    {"sm3", &CpuArchState::id_aa64isar0, 36, 1},
    {"sm4", &CpuArchState::id_aa64isar0, 40, 1},
    {"asimddp", &CpuArchState::id_aa64isar0, 44, 1},
    {"asimdfhm", &CpuArchState::id_aa64isar0, 48, 1},
    {"flagm", &CpuArchState::id_aa64isar0, 52, 1},
    {"dcpop", &CpuArchState::id_aa64isar1, 0, 1},
    {"dcpodp", &CpuArchState::id_aa64isar1, 0, 2},
    {"jscvt", &CpuArchState::id_aa64isar1, 12, 1},
    {"fcma", &CpuArchState::id_aa64isar1, 16, 1},
    {"lrcpc", &CpuArchState::id_aa64isar1, 20, 1},
    {"ilrcpc", &CpuArchState::id_aa64isar1, 20, 2},
    {"frint", &CpuArchState::id_aa64isar1, 32, 1},
    {"sb", &CpuArchState::id_aa64isar1, 36, 1},
    {"specres", &CpuArchState::id_aa64isar1, 40, 1},
    {"bf16", &CpuArchState::id_aa64isar1, 44, 1},
    {"bti", &CpuArchState::id_aa64pfr1, 0, 1},
    {"ssbs", &CpuArchState::id_aa64pfr1, 4, 1},
    {"mte", &CpuArchState::id_aa64pfr1, 8, 1},
};

bool feature_present(const CpuArchState& s, const FeatureBit& f) {
  unsigned v = static_cast<unsigned>(((s.*f.reg) >> f.shift) & 0xf);
  return v != 0xf && v >= f.min;
}

/* The "Features" value: space-separated names, in table order. */
size_t format_features(const CpuArchState& s, char* out, size_t outlen) {
  size_t used = 0;
  out[0] = '\0';
  for (const FeatureBit& f : kFeatures) {
    if (!feature_present(s, f)) {
      continue;
    }
    int n = snprintf(out + used, outlen - used, "%s%s", used > 0 ? " " : "",
                     f.name);
    if (n < 0 || static_cast<size_t>(n) >= outlen - used) {
      break;
    }
    used += static_cast<size_t>(n);
  }
  return used;
}

}  // namespace

extern "C" {

size_t cpu_info_fields(uint32_t index, char* buf, size_t buflen) {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  buf[0] = '\0';
  if (index >= kMaxCpus) {
    return 0;
  }
  const CpuArchState& s = g_cpus[index].arch;
  char features[512];
  size_t flen = format_features(s, features, sizeof(features));
  /* "pan" means the kernel is enforcing it, hardware or software. */
  if (g_pan_mode != 0 && flen + 4 < sizeof(features)) {
    snprintf(features + flen, sizeof(features) - flen, "%span",
             flen > 0 ? " " : "");
  }

  /* MIDR_EL1: implementer [31:24], variant [23:20], part [15:4], revision
   * [3:0]. Architecture is 8 (ARMv8): the MIDR architecture field reads 0xf
   * on ARMv8 cores, so it is not decoded. */
  const unsigned implementer = static_cast<unsigned>((s.midr >> 24) & 0xff);
  const unsigned variant = static_cast<unsigned>((s.midr >> 20) & 0xf);
  const unsigned part = static_cast<unsigned>((s.midr >> 4) & 0xfff);
  const unsigned revision = static_cast<unsigned>(s.midr & 0xf);

  int n = snprintf(buf, buflen,
                   "model name\t: DaveOS aarch64\n"
                   "BogoMIPS\t: 100.00\n"
                   "Features\t: %s\n"
                   "CPU implementer\t: 0x%02x\n"
                   "CPU architecture: 8\n"
                   "CPU variant\t: 0x%x\n"
                   "CPU part\t: 0x%03x\n"
                   "CPU revision\t: %u\n\n",
                   features, implementer, variant, part, revision);
  if (n < 0) {
    buf[0] = '\0';
    return 0;
  }
  if (static_cast<size_t>(n) >= buflen) {
    return buflen - 1;
  }
  return static_cast<size_t>(n);
}

void cpu_pmu_init(void) {
  CpuLocal* cpu = this_cpu();
  if (cpu == nullptr) {
    return;
  }
  CpuArchState& s = cpu->arch;
  s.pmu_ok = 0;
  uint64_t dfr0 = 0;
  __asm__ volatile("mrs %0, id_aa64dfr0_el1" : "=r"(dfr0));
  unsigned pmuver = static_cast<unsigned>((dfr0 >> 8) & 0xf);
  if (pmuver == 0 || pmuver == 0xf) {
    return;
  }

  /* Disable EL0 access and PMU overflow IRQs. */
  uint64_t zero = 0;
  uint64_t all = ~UINT64_C(0);
  __asm__ volatile("msr pmuserenr_el0, %0" : : "r"(zero));
  __asm__ volatile("msr pmintenclr_el1, %0" : : "r"(all));

  uint64_t pmcr = 0;
  __asm__ volatile("mrs %0, pmcr_el0" : "=r"(pmcr));
  unsigned n = static_cast<unsigned>((pmcr >> 11) & 0x1f);
  /* E | C | P: enable, reset cycle counter, reset event counters. LC keeps
   * the cycle counter 64-bit when the implementation supports it. */
  pmcr |= 1ull | (1ull << 1) | (1ull << 2) | (1ull << 6);
  __asm__ volatile("msr pmcr_el0, %0; isb" : : "r"(pmcr));

  uint64_t enable = 1ull << 31;
  if (n > 0) {
    pmu_set_event(0, 0x08); /* INST_RETIRED */
    enable |= 1ull << 0;
  }
  if (n > 1) {
    pmu_set_event(1, 0x03); /* L1D_CACHE_REFILL */
    enable |= 1ull << 1;
  }
  if (n > 2) {
    pmu_set_event(2, 0x17); /* L2D_CACHE_REFILL */
    enable |= 1ull << 2;
  }
  if (n > 3) {
    pmu_set_event(3, 0x05); /* L1D_TLB_REFILL */
    enable |= 1ull << 3;
  }
  __asm__ volatile("msr pmcntenset_el0, %0; isb" : : "r"(enable));

  s.pmu_last_cyc = pmu_read_cycle32();
  s.pmu_last_inst = n > 0 ? pmu_read_event32(0) : 0;
  s.pmu_last_l1d = n > 1 ? pmu_read_event32(1) : 0;
  s.pmu_last_l2d = n > 2 ? pmu_read_event32(2) : 0;
  s.pmu_last_tlb = n > 3 ? pmu_read_event32(3) : 0;
  s.pmu_cycles = 0;
  s.pmu_inst = 0;
  s.pmu_l1d_refill = 0;
  s.pmu_l2d_refill = 0;
  s.pmu_tlb_refill = 0;
  s.pmu_n = n;
  s.pmu_ok = 1;
}

void cpu_pmu_sample(void) {
  CpuLocal* cpu = this_cpu();
  if (cpu == nullptr || cpu->arch.pmu_ok == 0) {
    return;
  }
  CpuArchState& s = cpu->arch;
  s.pmu_cycles += pmu_delta(pmu_read_cycle32(), &s.pmu_last_cyc);
  if (s.pmu_n > 0) {
    s.pmu_inst += pmu_delta(pmu_read_event32(0), &s.pmu_last_inst);
  }
  if (s.pmu_n > 1) {
    s.pmu_l1d_refill += pmu_delta(pmu_read_event32(1), &s.pmu_last_l1d);
  }
  if (s.pmu_n > 2) {
    s.pmu_l2d_refill += pmu_delta(pmu_read_event32(2), &s.pmu_last_l2d);
  }
  if (s.pmu_n > 3) {
    s.pmu_tlb_refill += pmu_delta(pmu_read_event32(3), &s.pmu_last_tlb);
  }
}

bool cpu_pmu_available(void) {
  for (uint32_t i = 0; i < g_cpu_count; i++) {
    if (g_cpus[i].arch.pmu_ok != 0) {
      return true;
    }
  }
  return this_cpu() != nullptr && this_cpu()->arch.pmu_ok != 0;
}

void cpu_pmu_counts(uint32_t index, CpuPmuCounts* out) {
  if (out == nullptr) {
    return;
  }
  *out = CpuPmuCounts{};
  if (index >= kMaxCpus) {
    return;
  }
  if (this_cpu() != nullptr && this_cpu()->index == index) {
    cpu_pmu_sample();
  }
  const CpuArchState& s = g_cpus[index].arch;
  out->cycles = s.pmu_cycles;
  out->inst = s.pmu_inst;
  out->l1d_refill = s.pmu_l1d_refill;
  out->l2d_refill = s.pmu_l2d_refill;
  out->tlb_refill = s.pmu_tlb_refill;
}

void cpu_sctlr_enable_wxn(void) {
  uint64_t sctlr = 0;
  __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
  sctlr |= (1ull << 19); /* WXN */
  __asm__ volatile("msr sctlr_el1, %0; isb" : : "r"(sctlr));
}

void cpu_sctlr_enable_stack_align(void) {
  // Linux AArch64 programs may use unaligned accesses to Normal memory.
  // Keep SP-based accesses 16-byte aligned at both privilege levels.
  uint64_t sctlr = 0;
  __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
  sctlr &= ~(1ull << 1);              /* A */
  sctlr |= (1ull << 3) | (1ull << 4); /* SA, SA0 */
  __asm__ volatile("msr sctlr_el1, %0; isb" : : "r"(sctlr) : "memory");
  __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
  printf("safety: SCTLR=%llx (SA=%llu SA0=%llu A=%llu)\n",
         (unsigned long long)sctlr, (unsigned long long)((sctlr >> 3) & 1),
         (unsigned long long)((sctlr >> 4) & 1),
         (unsigned long long)((sctlr >> 1) & 1));
}

}  // extern "C"
