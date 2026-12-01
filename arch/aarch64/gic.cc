#include "gic.h"

#include "cmdline.h"
#include "uart.h"

#include <stdint.h>

namespace {

/* Distributor / redistributor offsets (GICv2 + GICv3 shared where noted). */
constexpr uint32_t kGicdCtlr = 0x000;
constexpr uint32_t kGicdIsenabler = 0x100;
constexpr uint32_t kGicdIgroupr = 0x080;
constexpr uint32_t kGicdIpriority = 0x400;
constexpr uint32_t kGicdIrouter = 0x6000;

constexpr uint32_t kGiccCtlr = 0x000;
constexpr uint32_t kGiccPmr = 0x004;
constexpr uint32_t kGiccIar = 0x00c;
constexpr uint32_t kGiccEoir = 0x010;

constexpr uint32_t kGicrWaker = 0x014;
constexpr uint32_t kGicrCtlr = 0x000;
/* SGI base = redistributor RD + 0x10000 */
constexpr uint32_t kGicrSgiBase = 0x10000;
constexpr uint32_t kGicrIsenabler0 = kGicrSgiBase + 0x100;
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
}

void Gic::wait_gicd_rwp() {
  while ((reg(dist_, kGicdCtlr) & kGicdCtlrRwp) != 0) {
  }
}

void Gic::wait_gicr_rwp() {
  while ((reg(redist_, kGicrCtlr) & kGicrCtlrRwp) != 0) {
  }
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

void Gic::init_v2() {
  /* Forward group-0 interrupts; accept all priorities on this CPU. */
  reg(dist_, kGicdCtlr) = 1u;
  reg(cpu_, kGiccPmr) = 0xffu;
  reg(cpu_, kGiccCtlr) = 1u;
}

void Gic::init_v3() {
  /* Bring the local redistributor online. */
  uint32_t waker = reg(redist_, kGicrWaker);
  waker &= ~kGicrWakerProcessorSleep;
  reg(redist_, kGicrWaker) = waker;
  while ((reg(redist_, kGicrWaker) & kGicrWakerChildrenAsleep) != 0) {
  }

  /* SGI/PPI: Group-1, default priority. */
  reg(redist_, kGicrIgroupr0) = ~0u;
  for (unsigned i = 0; i < 32u; i += 4u) {
    reg(redist_, kGicrIpriority + i) = kDefPriX4;
  }
  wait_gicr_rwp();

  /* Distributor: disable while programming, then ARE + Group-1. */
  reg(dist_, kGicdCtlr) = 0;
  wait_gicd_rwp();

  /* SPIs 32..255 as Group-1 with a default priority (covers virt UART/virtio). */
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

  gicv3_cpu_sre_enable();
  gicv3_cpu_set_pmr(0xffu);
  gicv3_cpu_set_bpr1(0);
  gicv3_cpu_enable_grp1();
}

void Gic::init() {
  version_ = select_version();
  if (version_ == GicVersion::V3) {
    init_v3();
    uart.puts("gic: v3 (GICD+GICR+ICC)\n");
  } else {
    init_v2();
    uart.puts("gic: v2 (GICD+GICC)\n");
  }
}

void Gic::enable_irq_v2(unsigned int id) {
  unsigned int r = id / 32u;
  unsigned int bit = id % 32u;
  unsigned int pri_reg = id / 4u;
  unsigned int pri_shift = (id % 4u) * 8u;

  uint32_t& pri = reg(dist_, kGicdIpriority + 4u * pri_reg);
  pri &= ~(0xffu << pri_shift);
  pri |= (kDefPri << pri_shift);

  reg(dist_, kGicdIsenabler + 4u * r) = 1u << bit;
}

void Gic::enable_irq_v3(unsigned int id) {
  if (id < 32u) {
    /* PPI/SGI live in the redistributor SGI frame. */
    unsigned int pri_reg = id / 4u;
    unsigned int pri_shift = (id % 4u) * 8u;
    uint32_t& pri = reg(redist_, kGicrIpriority + 4u * pri_reg);
    pri &= ~(0xffu << pri_shift);
    pri |= (kDefPri << pri_shift);
    reg(redist_, kGicrIsenabler0) = 1u << id;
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
