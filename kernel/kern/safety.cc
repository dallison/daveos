#include "safety.h"

#include "board.h"
#include "cpu.h"
#include "directmap.h"
#include "pmm.h"
#include "physmem.h"
#include "timer.h"

#include <stdio.h>
#include <string.h>

#ifndef DAVEOS_CONFIG_KMOD_GPIO
#define DAVEOS_CONFIG_KMOD_GPIO 0
#endif
#ifndef DAVEOS_CONFIG_KMOD_I2C
#define DAVEOS_CONFIG_KMOD_I2C 0
#endif
#ifndef DAVEOS_CONFIG_KMOD_SPI
#define DAVEOS_CONFIG_KMOD_SPI 0
#endif
#ifndef DAVEOS_CONFIG_KMOD_HDMI
#define DAVEOS_CONFIG_KMOD_HDMI 0
#endif
#ifndef DAVEOS_CONFIG_KMOD_VIRTIO_NET
#define DAVEOS_CONFIG_KMOD_VIRTIO_NET 0
#endif
#ifndef DAVEOS_CONFIG_KMOD_USB_STORAGE
#define DAVEOS_CONFIG_KMOD_USB_STORAGE 0
#endif

extern "C" {
int daveos_gpio_mod_init();
int daveos_i2c_mod_init();
int daveos_spi_mod_init();
int daveos_hdmi_mod_init();
int daveos_virtio_net_mod_init();
int daveos_usb_storage_mod_init();
}

namespace {

constexpr uint8_t kPaint = 0xa5;
bool g_watchdog_ready = false;

uintptr_t sym_pa(const char* sym) {
  return virt_to_phys(reinterpret_cast<uintptr_t>(sym));
}

uint64_t text_attrs() {
  return DirectMap::kLeafAf | DirectMap::kLeafIsh | DirectMap::kLeafNormal |
         DirectMap::kLeafRo | DirectMap::kLeafUxn;
}

uint64_t ro_attrs() {
  return DirectMap::kLeafAf | DirectMap::kLeafIsh | DirectMap::kLeafNormal |
         DirectMap::kLeafRo | DirectMap::kLeafUxn | DirectMap::kLeafPxn;
}

uint64_t rw_attrs() {
  return DirectMap::kLeafAf | DirectMap::kLeafIsh | DirectMap::kLeafNormal |
         DirectMap::kLeafUxn | DirectMap::kLeafPxn;
}

bool protect_range(uintptr_t lo, uintptr_t hi, uint64_t attrs) {
  lo &= ~(PAGE_SIZE - 1u);
  hi = (hi + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u);
  for (uintptr_t pa = lo; pa < hi; pa += PAGE_SIZE) {
    if (!directmap.set_page_attrs(pa, attrs)) {
      return false;
    }
  }
  return true;
}

}  // namespace

bool safety_enabled() { return kSafetyBuild; }

void safety_harden_map() {
  if (!kSafetyBuild) {
    return;
  }
  uintptr_t text_lo = sym_pa(_text_start);
  uintptr_t text_hi = sym_pa(_text_end);
  uintptr_t ro_lo = sym_pa(_rodata_start);
  uintptr_t ro_hi = sym_pa(_rodata_end);
  uintptr_t data_lo = sym_pa(_data_start);
  uintptr_t data_hi = sym_pa(_end);
  printf("safety: split text=%lx-%lx ro=%lx-%lx rw=%lx-%lx\n",
         (unsigned long)text_lo, (unsigned long)text_hi, (unsigned long)ro_lo,
         (unsigned long)ro_hi, (unsigned long)data_lo, (unsigned long)data_hi);
  if (!protect_range(text_lo, text_hi, text_attrs())) {
    printf("safety: text split failed\n");
    for (;;) {
    }
  }
  printf("safety: text protected\n");
  if (!protect_range(ro_lo, ro_hi, ro_attrs())) {
    printf("safety: rodata split failed\n");
    for (;;) {
    }
  }
  printf("safety: rodata protected\n");
  if (!protect_range(data_lo, data_hi, rw_attrs())) {
    printf("safety: data split failed\n");
    for (;;) {
    }
  }
  printf("safety: data protected\n");
  if (pmm.zero_page() != nullptr) {
    uintptr_t zpa = pmm.zero_page_phys();
    if (!directmap.set_page_attrs(zpa, ro_attrs())) {
      printf("safety: zero page protect failed\n");
      for (;;) {
      }
    }
  }
  /* Remaining RAM stays in 1 GiB blocks. WXN makes those writable blocks
   * non-executable. PXN on the image data leaves is already set. */
  cpu_sctlr_enable_wxn();
  const uint64_t text_leaf = directmap.page_attrs(text_lo);
  const uint64_t data_leaf = directmap.page_attrs(data_lo);
  const uint64_t zero_leaf =
      pmm.zero_page() != nullptr ? directmap.page_attrs(pmm.zero_page_phys())
                                 : 0;
  const bool text_ok = (text_leaf & DirectMap::kLeafRo) != 0 &&
                       (text_leaf & DirectMap::kLeafPxn) == 0;
  const bool data_ok = (data_leaf & DirectMap::kLeafPxn) != 0 &&
                       (data_leaf & DirectMap::kLeafUxn) != 0;
  const bool zero_ok = zero_leaf == 0 || ((zero_leaf & DirectMap::kLeafRo) != 0 &&
                                          (zero_leaf & DirectMap::kLeafPxn) != 0);
  if (!text_ok || !data_ok || !zero_ok) {
    printf("safety: wxn probe failed text=%llx data=%llx zero=%llx\n",
           (unsigned long long)text_leaf, (unsigned long long)data_leaf,
           (unsigned long long)zero_leaf);
    for (;;) {
    }
  }
  printf("safety: wxn probes ok\n");
  printf("safety: wxn text=%lx-%lx ro=%lx-%lx rw=%lx-%lx\n",
         (unsigned long)text_lo, (unsigned long)text_hi, (unsigned long)ro_lo,
         (unsigned long)ro_hi, (unsigned long)data_lo, (unsigned long)data_hi);
}

void* kmap_frame(void* frame) {
  if (frame == nullptr) {
    return nullptr;
  }
  if (!kSafetyBuild) {
    return frame;
  }
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(frame));
  if (pmm.is_secret(pa)) {
    return nullptr;
  }
  /* Pin every hidden user frame, including one that another pin already
   * made visible. Skipping the nested pin lets the outer unpin hide the
   * page while this mapping is still in use. */
  if (pa >= pmm.ram_base_phys() &&
      pmm.use_at((pa - pmm.ram_base_phys()) / PAGE_SIZE) == PageUse::User) {
    if (!directmap.pin(pa)) {
      return nullptr;
    }
    return frame;
  }
  if (!directmap.is_hidden(pa)) {
    return frame;
  }
  if (!directmap.pin(pa)) {
    return nullptr;
  }
  return frame;
}

void kunmap_frame(void* frame) {
  if (frame == nullptr || !kSafetyBuild) {
    return;
  }
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(frame));
  if (pmm.is_secret(pa)) {
    return;
  }
  if (pa >= pmm.ram_base_phys() &&
      pmm.use_at((pa - pmm.ram_base_phys()) / PAGE_SIZE) == PageUse::User) {
    directmap.unpin(pa);
  }
}

void safety_paint_stack(void* base, size_t bytes) {
  if (base == nullptr || bytes == 0) {
    return;
  }
  memset(base, kPaint, bytes);
}

size_t safety_stack_high_water(const void* base, size_t bytes) {
  const auto* p = static_cast<const uint8_t*>(base);
  size_t i = 0;
  while (i < bytes && p[i] == kPaint) {
    i++;
  }
  return bytes - i;
}

void syscall_allow_deny_all(SyscallAllow* allow) {
  if (allow == nullptr) {
    return;
  }
  memset(allow->bits, 0, sizeof(allow->bits));
  allow->active = true;
}

void syscall_allow_set(SyscallAllow* allow, uint64_t nr, bool on) {
  if (allow == nullptr) {
    return;
  }
  uint64_t idx = nr;
  if (nr >= 0x1000u) {
    idx = 4096u + (nr - 0x1000u);
  }
  if (idx >= kSyscallAllowWords * 64u) {
    return;
  }
  uint64_t mask = 1ull << (idx & 63u);
  if (on) {
    allow->bits[idx / 64u] |= mask;
  } else {
    allow->bits[idx / 64u] &= ~mask;
  }
}

void syscall_allow_unix(SyscallAllow* allow) {
  if (allow == nullptr) {
    return;
  }
  /* Default-deny, then permit the Unix set the shell and services use.
   * Linux numbers run past 300 (pidfd, clone3, memfd_secret). DaveOS
   * private calls run past 0x103f (pipe geometry, pmem). ptrace (117),
   * init_module (105), delete_module (106), and finit_module (273) stay
   * off. */
  syscall_allow_deny_all(allow);
  for (uint64_t nr = 0; nr < 512; nr++) {
    if (nr == 105 || nr == 106 || nr == 117 || nr == 273) {
      continue;
    }
    syscall_allow_set(allow, nr, true);
  }
  for (uint64_t nr = 0x1000; nr < 0x1080; nr++) {
    syscall_allow_set(allow, nr, true);
  }
}

bool syscall_allowed(const SyscallAllow* allow, uint64_t nr) {
  if (!kSafetyBuild) {
    return true;
  }
  if (allow == nullptr || !allow->active) {
    return false;
  }
  uint64_t idx = nr;
  if (nr >= 0x1000u) {
    idx = 4096u + (nr - 0x1000u);
  }
  if (idx >= kSyscallAllowWords * 64u) {
    return false;
  }
  return (allow->bits[idx / 64u] & (1ull << (idx & 63u))) != 0;
}

void safety_init_builtin_drivers() {
  if (!kSafetyBuild) {
    return;
  }
#if DAVEOS_CONFIG_SAFETY && DAVEOS_CONFIG_KMOD_GPIO
  if (daveos_gpio_mod_init() != 0) {
    printf("safety: gpio builtin init failed\n");
  }
#endif
#if DAVEOS_CONFIG_SAFETY && DAVEOS_CONFIG_KMOD_I2C
  if (daveos_i2c_mod_init() != 0) {
    printf("safety: i2c builtin init failed\n");
  }
#endif
#if DAVEOS_CONFIG_SAFETY && DAVEOS_CONFIG_KMOD_SPI
  if (daveos_spi_mod_init() != 0) {
    printf("safety: spi builtin init failed\n");
  }
#endif
#if DAVEOS_CONFIG_SAFETY && DAVEOS_CONFIG_KMOD_HDMI
  if (daveos_hdmi_mod_init() != 0) {
    printf("safety: hdmi builtin init failed\n");
  }
#endif
#if DAVEOS_CONFIG_SAFETY && DAVEOS_CONFIG_KMOD_VIRTIO_NET
  if (daveos_virtio_net_mod_init() != 0) {
    printf("safety: virtio_net builtin init failed\n");
  }
#endif
  /* xHCI enumeration runs on its poll thread, so the disk is usually not
   * present yet. safety_usb_storage_attach retries from that thread. */
  safety_usb_storage_attach();
}

void safety_usb_storage_attach() {
  if (!kSafetyBuild) {
    return;
  }
#if DAVEOS_CONFIG_SAFETY && DAVEOS_CONFIG_KMOD_USB_STORAGE
  static bool bound = false;
  if (bound) {
    return;
  }
  if (daveos_usb_storage_mod_init() == 0) {
    bound = true;
  }
#endif
}

/* Implemented in the board watchdog / SMMU / EL2 files. */
void safety_watchdog_init();
void safety_serror_init();

void safety_init_cpu() {
  if (!kSafetyBuild) {
    return;
  }
  uint64_t sp = 0;
  __asm__ volatile("mov %0, sp" : "=r"(sp));
  printf("safety: enabling alignment checks sp=%llx\n",
         (unsigned long long)sp);
  cpu_sctlr_enable_align();
  printf("safety: alignment checks on\n");
  safety_serror_init();
  printf("safety: arming watchdog\n");
  safety_watchdog_init();
  g_watchdog_ready = true;
  printf("safety: align+serror+watchdog armed\n");
}

void safety_watchdog_kick() {
  if (!kSafetyBuild || !g_watchdog_ready) {
    return;
  }
  safety_watchdog_pet();
}
