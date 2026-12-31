#include "boot_late.h"

#include "safety.h"
#include "sched.h"
#include "thread.h"
#include "xhci.h"

#if defined(DAVEOS_BOARD_RPI4) && !DAVEOS_CONFIG_SERVICES
#include "cyw43455.h"
#endif

#include <stdio.h>

namespace {

bool g_late_done = false;

#if defined(DAVEOS_BOARD_RPI4) && !DAVEOS_CONFIG_SERVICES
void* g_wifi_stack = nullptr;

void wifi_bringup(void*) {
  if (Cyw43455::init() != 0) {
    printf("cyw43455: init failed\n");
  }
}
#endif

}  // namespace

void boot_late_devices() {
  if (g_late_done) {
    return;
  }
  g_late_done = true;
  Xhci::start_poll();
#if defined(DAVEOS_BOARD_RPI4) && !DAVEOS_CONFIG_SERVICES
  if (kSafetyBuild) {
    printf("cyw43455: skipped on the safety overlay\n");
  } else {
    if (g_wifi_stack == nullptr) {
      g_wifi_stack = thread_alloc_kstack();
    }
    if (g_wifi_stack == nullptr ||
        !scheduler.create("wifi", wifi_bringup, nullptr, 20, g_wifi_stack,
                          THREAD_KSTACK_SIZE)) {
      printf("wifi bring-up thread failed\n");
    }
  }
#endif
}
