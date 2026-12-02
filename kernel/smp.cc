#include "smp.h"

#include "board.h"
#include "cmdline.h"
#include "cpu.h"
#include "gic.h"
#include "mmu.h"
#include "thread.h"
#include "timer.h"

#include <stdio.h>
#include <string.h>

extern "C" {
extern uint64_t mmu_l1_table[];
void exceptions_init(void);
void timer_enable_el0_pct(void);
int64_t psci_cpu_on(uint64_t mpidr, uint64_t entry_pa, uint64_t context);
uint64_t cpu_read_mpidr(void);
uint64_t timer_get_freq(void);
uint64_t timer_get_count(void);

struct SmpMail {
  uint64_t l1_pa;
  uint64_t sp_va;
  uint64_t self_va;
  uint64_t index;
};
SmpMail smp_mail;
}

namespace {

void enable_fp() {
  uint64_t cpacr = 0;
  __asm__ volatile("mrs %0, cpacr_el1" : "=r"(cpacr));
  cpacr |= 3ull << 20;
  __asm__ volatile("msr cpacr_el1, %0; isb" : : "r"(cpacr));
}

uint32_t parse_ncpu() {
  const char* v = Cmdline::value("daveos.ncpu");
  if (v == nullptr || v[0] < '0' || v[0] > '9') {
    return 1;
  }
  uint32_t n = 0;
  for (const char* p = v; *p >= '0' && *p <= '9'; p++) {
    n = n * 10u + static_cast<uint32_t>(*p - '0');
    if (n > kMaxCpus) {
      return kMaxCpus;
    }
  }
  if (n < 1) {
    return 1;
  }
  return n;
}

}  // namespace

extern "C" void secondary_c_entry() {
  enable_fp();
  mmu_drop_identity();
  exceptions_init();
  CpuLocal* cpu = this_cpu();
  scheduler.init_idle_cpu(cpu);
  gic.init_cpu();
  gic.enable_irq(IRQ_CNTP);
  timer.init_cpu();
  timer_enable_el0_pct();
  __asm__ volatile("dsb sy" : : : "memory");
  cpu->online = 1;
  __asm__ volatile("dsb sy; sev" : : : "memory");
  while (scheduler.started_flag() == 0) {
    __asm__ volatile("wfe");
  }
  scheduler.enter_idle();
}

void smp_bringup() {
  g_cpus[0].index = 0;
  g_cpus[0].online = 1;
  g_cpu_count = 1;
  uint32_t want = parse_ncpu();
  if (want <= 1) {
    printf("smp: 1 cpu\n");
    return;
  }

  uint64_t freq = timer_get_freq();
  if (freq == 0) {
    freq = 1;
  }
  for (uint32_t i = 1; i < want; i++) {
    CpuLocal* cpu = &g_cpus[i];
    cpu->index = i;
    cpu->online = 0;
    uintptr_t top =
        reinterpret_cast<uintptr_t>(&g_idle_stacks[i][THREAD_KSTACK_SIZE]);
    top &= ~uintptr_t{0xf};
    smp_mail.l1_pa = virt_to_phys(reinterpret_cast<uintptr_t>(mmu_l1_table));
    smp_mail.sp_va = top;
    smp_mail.self_va = reinterpret_cast<uint64_t>(cpu);
    smp_mail.index = i;
    cpu_dcache_clean_va(reinterpret_cast<uintptr_t>(&smp_mail));
    cpu_memory_barrier();

    uintptr_t entry_pa =
        virt_to_phys(reinterpret_cast<uintptr_t>(&secondary_entry));
    int64_t rc = psci_cpu_on(i, entry_pa, i);
    if (rc != 0) {
      printf("smp: cpu %u CPU_ON failed %lld\n", i,
             static_cast<long long>(rc));
      break;
    }
    uint64_t deadline = timer_get_count() + freq;
    while (cpu->online == 0) {
      if (timer_get_count() > deadline) {
        printf("smp: cpu %u did not come online\n", i);
        rc = -1;
        break;
      }
      __asm__ volatile("yield");
    }
    if (rc != 0) {
      break;
    }
    g_cpu_count = i + 1;
    printf("smp: cpu %u online\n", i);
  }
  printf("smp: %u cpus\n", g_cpu_count);
}
