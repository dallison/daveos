// SPDX-License-Identifier: Apache-2.0
// Raspberry Pi 4 (BCM2711) hardware reboot and power-off via the PM watchdog
// controller (brcm,bcm2711-pm at 0xfe100000).
//
// Stock Raspberry Pi 4 firmware (armstub8) does not provide an EL3 PSCI
// handler, so PSCI SYSTEM_RESET / SYSTEM_OFF return without effect. Instead,
// trigger a full SoC reset through PM_WDOG + PM_RSTC. Encoding boot partition
// 63 in PM_RSTS instructs the Pi 4 bootloader EEPROM to power down / halt
// instead of booting again (matching Linux's bcm2835_power_off).

#include "board.h"
#include "cpu.h"

#include <stdint.h>

namespace {

constexpr uintptr_t kPmRstcOff = 0x1c;
constexpr uintptr_t kPmRstsOff = 0x20;
constexpr uintptr_t kPmWdogOff = 0x24;

constexpr uint32_t kPmPassword = 0x5a000000u;
constexpr uint32_t kPmRstcWrcfgClr = 0xffffffcfu;
constexpr uint32_t kPmRstcWrcfgFullReset = 0x00000020u;
/* 6-bit boot partition scattered across even bits [10,8,6,4,2,0]. */
constexpr uint32_t kPmRstsPartitionMask = 0x00000555u;
constexpr uint32_t kPmRstsHaltPartition = 0x00000555u; /* partition 63 */
constexpr uint32_t kPmWdogTicks = 10u; /* ~150 us at 65536 Hz */

inline volatile uint32_t& pm_reg(uintptr_t off) {
  return *reinterpret_cast<volatile uint32_t*>(BOARD_PM_BASE + off);
}

[[noreturn]] void bcm2711_watchdog_reset(uint32_t rsts_partition_bits) {
  cpu_disable_irqs();

  uint32_t rsts = pm_reg(kPmRstsOff);
  rsts &= ~kPmRstsPartitionMask;
  rsts |= (rsts_partition_bits & kPmRstsPartitionMask);
  pm_reg(kPmRstsOff) = kPmPassword | rsts;

  pm_reg(kPmWdogOff) = kPmPassword | kPmWdogTicks;

  uint32_t rstc = pm_reg(kPmRstcOff);
  rstc &= kPmRstcWrcfgClr;
  rstc |= kPmRstcWrcfgFullReset;
  pm_reg(kPmRstcOff) = kPmPassword | rstc;

  cpu_dma_barrier();
  for (;;) {
    cpu_wait_for_event();
  }
}

}  // namespace

extern "C" {

[[noreturn]] void cpu_reboot(void) {
  /* Partition 0 = normal reboot from the default boot partition. */
  bcm2711_watchdog_reset(0u);
}

[[noreturn]] void cpu_power_off(void) {
  /* Partition 63 = Pi 4 bootloader halt / power-off. */
  bcm2711_watchdog_reset(kPmRstsHaltPartition);
}

}  // extern "C"
