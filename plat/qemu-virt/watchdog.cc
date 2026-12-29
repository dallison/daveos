#include "board.h"
#include "cpu.h"
#include "safety.h"

#include <stdint.h>
#include <stdio.h>

#ifndef DAVEOS_CONFIG_SAFETY
#define DAVEOS_CONFIG_SAFETY 0
#endif

namespace {

/* QEMU virt -device sbsa-gwdt: refresh at 0x0f000000, control at 0x0f001000. */
constexpr uintptr_t kGwdtRefreshPhys = 0x0f000000ull;
constexpr uintptr_t kGwdtControlPhys = 0x0f001000ull;
constexpr uint32_t kWcsEnable = 1u;
constexpr uint32_t kWorTimeoutSec = 10;

volatile uint32_t& mmio(uintptr_t phys, uintptr_t off) {
  return *reinterpret_cast<volatile uint32_t*>(phys_to_virt(phys) + off);
}

bool g_ready = false;

}  // namespace

void safety_watchdog_init() {
#if DAVEOS_CONFIG_SAFETY
  uint64_t freq = 0;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
  if (freq == 0) {
    freq = 62500000ull;
  }
  /* Two-stage SBSA timeout: WS0 then WS1, each WOR ticks.  Use 10 s. */
  uint64_t wor = freq * kWorTimeoutSec;
  mmio(kGwdtControlPhys, 0xc) = static_cast<uint32_t>(wor >> 32); /* WORU */
  mmio(kGwdtControlPhys, 8) = static_cast<uint32_t>(wor);        /* WOR */
  mmio(kGwdtRefreshPhys, 0) = 0; /* WRR kick */
  mmio(kGwdtControlPhys, 0) = kWcsEnable; /* WCS */
  g_ready = true;
  printf("safety: sbsa watchdog armed\n");
#else
  (void)0;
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
  mmio(kGwdtRefreshPhys, 0) = 0;
#endif
}
