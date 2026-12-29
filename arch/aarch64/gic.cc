#include "gic.h"

#include "cmdline.h"
#include "cpu.h"
#include "intc.h"
#include "thread.h"
#include "uart.h"

#include <stdint.h>

namespace {

/* Distributor / redistributor offsets (GICv2 + GICv3 shared where noted). */
constexpr uint32_t kGicdCtlr = 0x000;
constexpr uint32_t kGicdIsenabler = 0x100;
constexpr uint32_t kGicdIcenabler = 0x180;
constexpr uint32_t kGicdIgroupr = 0x080;
constexpr uint32_t kGicdIpriority = 0x400;
constexpr uint32_t kGicdItargetsr = 0x800;
constexpr uint32_t kGicdIrouter = 0x6000;

constexpr uint32_t kGiccCtlr = 0x000;
constexpr uint32_t kGiccPmr = 0x004;
constexpr uint32_t kGiccIar = 0x00c;
constexpr uint32_t kGiccEoir = 0x010;

constexpr uint32_t kGicrTyper = 0x008;
constexpr uint32_t kGicV2Targets = 8;

/* GICR_TYPER.Affinity_Value packs Aff3:Aff2:Aff1:Aff0 in four bytes.
 * ICC_SGI1R selects a 16-CPU range (RS) within an affinity group. */
constexpr uint64_t sgi_target(uint64_t aff) {
  return ((aff & 0xff000000ull) << 24) | ((aff & 0xff0000ull) << 16) |
         ((aff & 0xff00ull) << 8) | ((aff & 0xf0ull) << 40) |
         (1ull << (aff & 15u));
}
static_assert(sgi_target(0x0f) == 0x8000);
static_assert(sgi_target(0x100) == 0x10001);
static_assert(sgi_target(0x10f) == 0x18000);
static_assert(sgi_target(0x10) == ((1ull << 44) | 1));
constexpr uint32_t kGicdSgir = 0xf00;
constexpr uint32_t kGicrWaker = 0x014;
constexpr uint32_t kGicrCtlr = 0x000;
/* SGI base = redistributor RD + 0x10000 */
constexpr uint32_t kGicrSgiBase = 0x10000;
constexpr uint32_t kGicrIsenabler0 = kGicrSgiBase + 0x100;
constexpr uint32_t kGicrIcenabler0 = kGicrSgiBase + 0x180;
constexpr uint32_t kGicrIgroupr0 = kGicrSgiBase + 0x080;
constexpr uint32_t kGicrIpriority = kGicrSgiBase + 0x400;

constexpr uint32_t kGicdCtlrRwp = 1u << 31;
constexpr uint32_t kGicdCtlrAreNs = 1u << 5;
constexpr uint32_t kGicdCtlrEnableG1A = 1u << 1;
constexpr uint32_t kGicdCtlrEnableG1 = 1u << 0;

constexpr uint32_t kGicrWakerProcessorSleep = 1u << 1;
constexpr uint32_t kGicrWakerChildrenAsleep = 1u << 2;
constexpr uint32_t kGicrCtlrRwp = 1u << 3;

constexpr uint32_t kDefPri = 0xa0u;
constexpr uint32_t kDefPriX4 =
    (kDefPri << 24) | (kDefPri << 16) | (kDefPri << 8) | kDefPri;

}  // namespace

extern "C" {
void gicv3_cpu_sre_enable(void);
void gicv3_cpu_set_pmr(uint64_t pmr);
void gicv3_cpu_set_bpr1(uint64_t bpr);
void gicv3_cpu_enable_grp1(void);
uint32_t gicv3_cpu_acknowledge(void);
void gicv3_cpu_eoi(uint32_t iar);
void gicv3_send_sgi(uint64_t value);
uint64_t cpu_read_mpidr(void);
}

void Gic::wait_gicd_rwp() {
  while ((reg(dist_, kGicdCtlr) & kGicdCtlrRwp) != 0) {
  }
}

void Gic::wait_gicr_rwp() {
  uintptr_t rd = this_cpu()->arch.gicr != 0 ? this_cpu()->arch.gicr : redist_;
  while ((reg(rd, kGicrCtlr) & kGicrCtlrRwp) != 0) {
  }
}

uint64_t Gic::cpu_mpidr(uint32_t index) {
  if (version_ == GicVersion::V2) {
    return index;
  }
  /* QEMU virt enumerates redistributors in CPU order. Stop at Last if
   * daveos.ncpu exceeds -smp rather than reading an absent frame. */
  uintptr_t rd = BOARD_GICR_BASE;
  for (uint32_t i = 0; i <= index; i++, rd += 0x20000) {
    uint64_t typer = reg64(rd, kGicrTyper);
    if (i == index) {
      uint64_t aff = typer >> 32;
      return (aff & 0xffffffu) | ((aff & 0xff000000u) << 8);
    }
    if ((typer & (1ull << 4)) != 0) {
      break;
    }
  }
  return ~uint64_t{0};
}

uintptr_t Gic::find_redist() {
  uint64_t mpidr = cpu_read_mpidr();
  uint64_t aff = ((mpidr & 0xffull) << 32) | ((mpidr & 0xff00ull) << 32) |
                 ((mpidr & 0xff0000ull) << 32) | ((mpidr & 0xff00000000ull) << 24);
  uintptr_t rd = BOARD_GICR_BASE;
  for (uint32_t n = 0; n < kMaxCpus; n++) {
    uint64_t typer = reg64(rd, kGicrTyper);
    if ((typer & 0xffffffff00000000ull) == aff) {
      return rd;
    }
    if ((typer & (1ull << 4)) != 0) {
      break;
    }
    rd += 0x20000;
  }
  return BOARD_GICR_BASE +
         static_cast<uintptr_t>(this_cpu()->index) * 0x20000u;
}

GicVersion Gic::select_version() {
  /*
   * Prefer an explicit cmdline.  Do not probe GICD_PIDR2 here: on QEMU
   * virt GICv2 that read can external-abort (FAR at GICD+0xFFE8) and halt
   * the boot.  HVF launchers pass daveos.gic=v3; everything else stays v2
   * (Pi 5 / TCG).
   */
  if (const char* v = Cmdline::value("daveos.gic"); v != nullptr) {
    if (v[0] == '3' || (v[0] == 'v' && v[1] == '3')) {
      return GicVersion::V3;
    }
    if (v[0] == '2' || (v[0] == 'v' && v[1] == '2')) {
      return GicVersion::V2;
    }
  }
  return GicVersion::V2;
}

void Gic::init_dist_v2() {
  /* Group-0 forwarding. Each CPU enables its banked interface in init_cpu. */
  reg(dist_, kGicdCtlr) = 1u;
}

void Gic::init_cpu_v2() {
  reg(cpu_, kGiccPmr) = 0xffu;
  reg(cpu_, kGiccCtlr) = 1u;
}

void Gic::init_dist_v3() {
  /* Distributor once. Redistributors and ICC_* are per CPU. */
  reg(dist_, kGicdCtlr) = 0;
  wait_gicd_rwp();

  /* SPIs 32..255 as Group-1. IROUTER stays 0 so devices interrupt CPU 0. */
  for (unsigned id = 32u; id < 256u; id += 32u) {
    reg(dist_, kGicdIgroupr + (id / 8u)) = ~0u;
  }
  for (unsigned id = 32u; id < 256u; id += 4u) {
    reg(dist_, kGicdIpriority + id) = kDefPriX4;
  }
  wait_gicd_rwp();

  reg(dist_, kGicdCtlr) =
      kGicdCtlrAreNs | kGicdCtlrEnableG1A | kGicdCtlrEnableG1;
  wait_gicd_rwp();
}

void Gic::init_cpu_v3() {
  uintptr_t rd = find_redist();
  this_cpu()->arch.gicr = rd;
  this_cpu()->arch.sgi_target = sgi_target(reg64(rd, kGicrTyper) >> 32);
  redist_ = rd;

  uint32_t waker = reg(rd, kGicrWaker);
  waker &= ~kGicrWakerProcessorSleep;
  reg(rd, kGicrWaker) = waker;
  while ((reg(rd, kGicrWaker) & kGicrWakerChildrenAsleep) != 0) {
  }

  reg(rd, kGicrIgroupr0) = ~0u;
  for (unsigned i = 0; i < 32u; i += 4u) {
    reg(rd, kGicrIpriority + i) = kDefPriX4;
  }
  wait_gicr_rwp();

  gicv3_cpu_sre_enable();
  gicv3_cpu_set_pmr(0xffu);
  gicv3_cpu_set_bpr1(0);
  gicv3_cpu_enable_grp1();
}

void Gic::init_cpu() {
  if (version_ == GicVersion::V3) {
    init_cpu_v3();
  } else {
    init_cpu_v2();
  }
  /* SGI 0 reschedule, SGI 1 timer reprogram. PPI/SGI enables are banked. */
  enable_irq(0);
  enable_irq(1);
}

void Gic::init() {
  version_ = select_version();
  if (version_ == GicVersion::V3) {
    init_dist_v3();
    uart.puts("gic: v3 (GICD+GICR+ICC)\n");
  } else {
    init_dist_v2();
    uart.puts("gic: v2 (GICD+GICC)\n");
  }
  init_cpu();
}

void Gic::send_ipi(uint32_t cpu, uint32_t sgi) {
  if (cpu >= Intc::ipi_cpu_limit()) {
    return;
  }
  if (version_ == GicVersion::V3) {
    gicv3_send_sgi(g_cpus[cpu].arch.sgi_target |
                   (static_cast<uint64_t>(sgi & 15u) << 24));
    return;
  }
  reg(dist_, kGicdSgir) = (1u << (16u + cpu)) | (sgi & 0xfu);
}

void Gic::enable_irq_v2(unsigned int id) {
  unsigned int r = id / 32u;
  unsigned int bit = id % 32u;
  unsigned int pri_reg = id / 4u;
  unsigned int pri_shift = (id % 4u) * 8u;

  uint32_t& pri = reg(dist_, kGicdIpriority + 4u * pri_reg);
  pri &= ~(0xffu << pri_shift);
  pri |= (kDefPri << pri_shift);

  /* Firmware may leave SPIs with no target. Route them to CPU0 as on v3.
   * SGI/PPI targets are banked and must not be programmed here. */
  if (id >= 32u) {
    auto& targets = reg(dist_, kGicdItargetsr + 4u * pri_reg);
    targets = (targets & ~(0xffu << pri_shift)) | (1u << pri_shift);
  }
  reg(dist_, kGicdIsenabler + 4u * r) = 1u << bit;
}

void Gic::enable_irq_v3(unsigned int id) {
  if (id < 32u) {
    /* PPI/SGI live in this CPU's redistributor SGI frame. */
    uintptr_t rd = this_cpu()->arch.gicr != 0 ? this_cpu()->arch.gicr : redist_;
    unsigned int pri_reg = id / 4u;
    unsigned int pri_shift = (id % 4u) * 8u;
    uint32_t& pri = reg(rd, kGicrIpriority + 4u * pri_reg);
    pri &= ~(0xffu << pri_shift);
    pri |= (kDefPri << pri_shift);
    reg(rd, kGicrIsenabler0) = 1u << id;
    wait_gicr_rwp();
    return;
  }

  unsigned int r = id / 32u;
  unsigned int bit = id % 32u;
  unsigned int pri_reg = id / 4u;
  unsigned int pri_shift = (id % 4u) * 8u;

  uint32_t& pri = reg(dist_, kGicdIpriority + 4u * pri_reg);
  pri &= ~(0xffu << pri_shift);
  pri |= (kDefPri << pri_shift);

  /* Route SPI to affinity 0.0.0.0 (CPU0). */
  reg64(dist_, kGicdIrouter + 8u * id) = 0;

  reg(dist_, kGicdIsenabler + 4u * r) = 1u << bit;
  wait_gicd_rwp();
}

void Gic::enable_irq(unsigned int id) {
  if (version_ == GicVersion::V3) {
    enable_irq_v3(id);
  } else {
    enable_irq_v2(id);
  }
}

void Gic::disable_irq_v2(unsigned int id) {
  unsigned int r = id / 32u;
  unsigned int bit = id % 32u;
  reg(dist_, kGicdIcenabler + 4u * r) = 1u << bit;
}

void Gic::disable_irq_v3(unsigned int id) {
  if (id < 32u) {
    uintptr_t rd = this_cpu()->arch.gicr != 0 ? this_cpu()->arch.gicr : redist_;
    reg(rd, kGicrIcenabler0) = 1u << id;
    wait_gicr_rwp();
    return;
  }
  unsigned int r = id / 32u;
  unsigned int bit = id % 32u;
  reg(dist_, kGicdIcenabler + 4u * r) = 1u << bit;
  wait_gicd_rwp();
}

void Gic::disable_irq(unsigned int id) {
  if (version_ == GicVersion::V3) {
    disable_irq_v3(id);
  } else {
    disable_irq_v2(id);
  }
}

uint32_t Gic::acknowledge() {
  if (version_ == GicVersion::V3) {
    return gicv3_cpu_acknowledge();
  }
  return reg(cpu_, kGiccIar);
}

void Gic::eoi(uint32_t iar) {
  if (version_ == GicVersion::V3) {
    gicv3_cpu_eoi(iar);
  } else {
    reg(cpu_, kGiccEoir) = iar;
  }
}

Gic gic;

namespace Intc {

uint32_t ipi_cpu_limit() {
  return gic.version() == GicVersion::V2 ? kGicV2Targets : kMaxCpus;
}

void init() { gic.init(); }

void init_cpu() { gic.init_cpu(); }

void enable_irq(uint32_t irq) { gic.enable_irq(irq); }

void disable_irq(uint32_t irq) { gic.disable_irq(irq); }

void send_ipi(uint32_t cpu, uint32_t sgi) { gic.send_ipi(cpu, sgi); }

uint32_t acknowledge() { return gic.acknowledge(); }

uint32_t irq_of(uint32_t token) { return token & 0x3ffu; }

bool is_spurious(uint32_t irq) { return irq >= 1020u; }

void eoi(uint32_t token) { gic.eoi(token); }

}  // namespace Intc
