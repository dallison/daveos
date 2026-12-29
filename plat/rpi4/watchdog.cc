#include "board.h"
#include "cpu.h"
#include "safety.h"

#include <stdint.h>
#include <stdio.h>

#ifndef DAVEOS_CONFIG_SAFETY
#define DAVEOS_CONFIG_SAFETY 0
#endif

namespace {

constexpr uintptr_t kPmRstcOff = 0x1c;
constexpr uintptr_t kPmWdogOff = 0x24;
constexpr uint32_t kPmPassword = 0x5a000000u;
constexpr uint32_t kPmRstcWrcfgClr = 0xffffffcfu;
constexpr uint32_t kPmRstcWrcfgFullReset = 0x00000020u;
/* ~1 s at 65536 Hz. Idle/tick kicks reload this. */
constexpr uint32_t kPmWdogTicks = 0xffffu;

inline volatile uint32_t& pm_reg(uintptr_t off) {
  return *reinterpret_cast<volatile uint32_t*>(BOARD_PM_BASE + off);
}

bool g_ready = false;

void bcm_kick() {
  pm_reg(kPmWdogOff) = kPmPassword | kPmWdogTicks;
  uint32_t rstc = pm_reg(kPmRstcOff);
  rstc &= kPmRstcWrcfgClr;
  rstc |= kPmRstcWrcfgFullReset;
  pm_reg(kPmRstcOff) = kPmPassword | rstc;
}

}  // namespace

void safety_watchdog_init() {
#if DAVEOS_CONFIG_SAFETY
  bcm_kick();
  g_ready = true;
  printf("safety: bcm watchdog armed\n");
#endif
}

void safety_watchdog_pet() {
#if DAVEOS_CONFIG_SAFETY
  if (!g_ready) {
    return;
  }
  extern uint32_t el2_monitor_live;
  if (el2_monitor_live != 0) {
    __asm__ volatile("hvc #0" : : : "memory");
    return;
  }
  bcm_kick();
#endif
}
