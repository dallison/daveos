#pragma once

#include <stdint.h>

#include "board.h"

/* GICv2 (GICD+GICC MMIO) or GICv3 (GICD+GICR MMIO, ICC_* system regs). */
enum class GicVersion : uint8_t { V2 = 2, V3 = 3 };

/* Private to arch/aarch64; portable code goes through the Intc namespace. */
class Gic {
 public:
  void init();
  /* Per-CPU redistributor (GICv3) or banked CPU interface (GICv2). */
  void init_cpu();
  void enable_irq(unsigned int id);
  void disable_irq(unsigned int id);
  /* SGI to one CPU. INTID 0 is reschedule; 1 asks CPU 0 to reprogram CNTP. */
  void send_ipi(uint32_t cpu, uint32_t sgi);
  uint32_t acknowledge();
  void eoi(uint32_t iar);

  GicVersion version() const { return version_; }
  /* PSCI CPU_ON takes the hardware affinity, not the logical index. */
  [[nodiscard]] uint64_t cpu_mpidr(uint32_t index);

 private:
  volatile uint32_t& reg(uintptr_t base, uint32_t off) {
    return *reinterpret_cast<volatile uint32_t*>(base + off);
  }
  volatile uint64_t& reg64(uintptr_t base, uint32_t off) {
    return *reinterpret_cast<volatile uint64_t*>(base + off);
  }

  void init_dist_v2();
  void init_cpu_v2();
  void init_dist_v3();
  void init_cpu_v3();
  [[nodiscard]] uintptr_t find_redist();
  void enable_irq_v2(unsigned int id);
  void enable_irq_v3(unsigned int id);
  void disable_irq_v2(unsigned int id);
  void disable_irq_v3(unsigned int id);
  void wait_gicd_rwp();
  void wait_gicr_rwp();

  GicVersion select_version();

  /* In-class init: boot.S does not run C++ global constructors. */
  uintptr_t dist_ = BOARD_GICD_BASE;
  uintptr_t cpu_ = BOARD_GICC_BASE;
  uintptr_t redist_ = BOARD_GICR_BASE; /* RD frame; SGI at +0x10000 */
  GicVersion version_ = GicVersion::V2;
};

extern Gic gic;
