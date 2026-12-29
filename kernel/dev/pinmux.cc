#include "dev/pinmux.h"

#include "board.h"
#include "mutex.h"

namespace {

/* Pins the board wires to kernel-owned peripherals, which a userspace
 * GPIO driver must never reconfigure. On Pi 4 (BCM2711), GPIO 14/15 are
 * the emergency PL011 UART0 console. */
#if defined(BOARD_GPIO_BASE_PHYS)
constexpr uint64_t kBoardReservedGpio =
    (UINT64_C(1) << 14) | (UINT64_C(1) << 15);
#else
constexpr uint64_t kBoardReservedGpio = 0;
#endif

Mutex g_lock;
uint64_t g_claimed = 0;

}  // namespace

uint64_t hw_pinmux_reserved() {
  MutexGuard g(g_lock);
  return kBoardReservedGpio | g_claimed;
}

KStatus hw_pinmux_claim(uint64_t mask) {
  MutexGuard g(g_lock);
  if (((kBoardReservedGpio | g_claimed) & mask) != 0) {
    return kerr(KError::Busy);
  }
  g_claimed |= mask;
  return kok();
}

void hw_pinmux_release(uint64_t mask) {
  MutexGuard g(g_lock);
  g_claimed &= ~mask;
}
