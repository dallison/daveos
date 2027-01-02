// Privileged Access Never bring-up and the boot self-check.
// Portable code calls cpu_pan_init / cpu_pan_self_check (kernel/sched/cpu.h).

#include "cpu.h"
#include "pan.h"

#include "board.h"
#include "irqsave.h"
#include "mmu.h"
#include "pgtable.h"
#include "pmm.h"
#include "thread.h"
#include "vmm.h"

#include <stdio.h>

extern "C" {
extern uint64_t mmu_empty_user_l1[];
int pan_touch_user(uintptr_t va);
void pan_touch_faulted(void);
}

extern "C" {
uint32_t g_pan_mode;
uint64_t g_pan_spsr_bit;
uint64_t g_pan_empty_ttbr0;
uint64_t g_pan_ttbr0[kMaxCpus];
uint64_t g_pan_probe_elr;
uint64_t g_pan_probe_resume;
}

namespace {

constexpr uintptr_t kProbeVa = 0x400000;
constexpr uint64_t kSctlrSpan = uint64_t{1} << 23;

[[noreturn]] void pan_fail(const char* why) {
  printf("pan: self-check failed: %s\n", why);
  for (;;) {
    cpu_wait_for_interrupt();
  }
}

void pan_hw_set(bool on) {
  uint64_t pan = on ? TRAP_SPSR_PAN : 0;
  __asm__ volatile("msr pan, %0; isb" : : "r"(pan) : "memory");
}

bool pan_hw_set_now() {
  uint64_t pan = 0;
  __asm__ volatile("mrs %0, pan" : "=r"(pan));
  return (pan & TRAP_SPSR_PAN) != 0;
}

void pan_hw_enable() {
  uint64_t sctlr = 0;
  __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
  sctlr &= ~kSctlrSpan;
  __asm__ volatile("msr sctlr_el1, %0; isb" : : "r"(sctlr) : "memory");
  pan_hw_set(true);
}

/* Arm the probe, touch, then disarm. -1 means the load faulted. */
int pan_touch(uintptr_t va) {
  g_pan_probe_elr = reinterpret_cast<uint64_t>(&pan_touch_user);
  int got = pan_touch_user(va);
  g_pan_probe_elr = 0;
  return got;
}

const char* check_hardware(uintptr_t root_pa, volatile uint8_t* bytes) {
  if (!pan_hw_set_now()) {
    return "PAN clear after return to the kernel";
  }
  mmu_switch_ttbr0(root_pa);
  pan_hw_set(true);
  int blocked = pan_touch(kProbeVa);
  bool direct_ok = bytes[0] == 0x5a;
  /* A permission fault can leave a stale TLB entry. Reinstall and walk again. */
  mmu_switch_ttbr0(root_pa);
  pan_hw_set(false);
  int opened = pan_touch(kProbeVa);
  pan_hw_set(true);
  mmu_switch_ttbr0(g_pan_empty_ttbr0);
  if (blocked != -1) {
    return "hardware PAN did not block a user load";
  }
  if (!direct_ok) {
    return "direct map changed under PAN";
  }
  if (opened != 0x5a) {
    return "user page not readable with PAN clear";
  }
  if (!pan_hw_set_now()) {
    return "PAN did not turn back on";
  }
  return nullptr;
}

const char* check_software(uintptr_t root_pa, volatile uint8_t* bytes) {
  mmu_set_ttbr0(g_pan_empty_ttbr0);
  int blocked = pan_touch(kProbeVa);
  if (blocked != -1) {
    return "software PAN did not block a user load";
  }
  if (bytes[0] != 0x5a) {
    return "direct map changed under software PAN";
  }
  mmu_set_ttbr0(root_pa | kPanUserAsid);
  int opened = pan_touch(kProbeVa);
  mmu_set_ttbr0(g_pan_empty_ttbr0);
  /* Probe BEFORE flushing the TLB: ASID 0 (empty root) must not hit the
   * cached ASID 1 user translation. */
  int again = pan_touch(kProbeVa);
  /* Drop the ASID-1 entry created by the successful touch. */
  mmu_switch_ttbr0(g_pan_empty_ttbr0);
  if (opened != 0x5a) {
    return "user translation did not answer at EL1";
  }
  if (again != -1) {
    return "software PAN did not block cached user translation without TLB flush";
  }
  return nullptr;
}

}  // namespace

extern "C" void cpu_pan_init(void) {
  uint32_t index = this_cpu()->index;
  if (index >= kMaxCpus) {
    return;
  }
  if (index == 0) {
    unsigned field =
        static_cast<unsigned>((g_cpus[0].arch.id_aa64mmfr1 >> 20) & 0xfu);
    bool hw = field != 0xfu && field >= 1u;
    g_pan_empty_ttbr0 =
        virt_to_phys(reinterpret_cast<uintptr_t>(mmu_empty_user_l1));
    g_pan_spsr_bit = hw ? TRAP_SPSR_PAN : 0;
    g_pan_probe_resume = reinterpret_cast<uint64_t>(&pan_touch_faulted);
    cpu_memory_barrier();
    g_pan_mode = hw ? 1u : 2u;
    printf("pan: %s\n", hw ? "hardware" : "software");
  }
  g_pan_ttbr0[index] = g_pan_empty_ttbr0;
  if (g_pan_mode == 1u) {
    pan_hw_enable();
  } else if (g_pan_mode == 2u) {
    mmu_set_ttbr0(g_pan_empty_ttbr0);
  }
}

extern "C" uint64_t cpu_pan_probe_resume(uint64_t elr) {
  if (g_pan_probe_elr != 0 && elr == g_pan_probe_elr) {
    return g_pan_probe_resume;
  }
  return 0;
}

extern "C" void cpu_pan_self_check(void) {
  if (g_pan_mode != 1u && g_pan_mode != 2u) {
    pan_fail("not initialized");
  }
  uint64_t* root = nullptr;
  if (auto st = Pgtable::create(&root); !st || root == nullptr) {
    pan_fail("page table");
  }
  auto page = pmm.alloc();
  if (!page) {
    Pgtable::destroy(root);
    pan_fail("frame");
  }
  void* kpage = *page;
  Pgtable::Leaf leaf{};
  leaf.pa = virt_to_phys(reinterpret_cast<uintptr_t>(kpage));
  leaf.prot = VMM_PAGE_RW_EL0;
  if (auto st = Pgtable::install(root, kProbeVa, leaf); !st) {
    pmm.free(kpage);
    Pgtable::destroy(root);
    pan_fail("map");
  }
  auto* bytes = static_cast<volatile uint8_t*>(kpage);
  bytes[0] = 0x5a;

  const char* err = nullptr;
  uintptr_t root_pa = virt_to_phys(reinterpret_cast<uintptr_t>(root));
  {
    IrqSave irq;
    if (g_pan_mode == 1u) {
      err = check_hardware(root_pa, bytes);
      pan_hw_set(true);
    } else {
      err = check_software(root_pa, bytes);
    }
    /* Drop any ASID-1 entry for this page before it is freed. */
    mmu_switch_ttbr0(g_pan_empty_ttbr0);
  }
  Pgtable::destroy(root);
  if (err != nullptr) {
    pan_fail(err);
  }
  printf("pan: ok\n");
}
