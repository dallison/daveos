// AArch64 secondary-CPU bring-up. The boot CPU publishes a mailbox and calls
// PSCI CPU_ON; secondary_entry (smp.S) turns the MMU on with the shared kernel
// L1 and jumps to the high half, then secondary_c_entry runs the arch steps and
// hands over to the portable smp_secondary_main().

#include "smp.h"

#include "board.h"
#include "cpu.h"
#include "gic.h"
#include "mmu.h"
#include "thread.h"

#include <stdint.h>

extern "C" {
extern uint64_t mmu_l1_table[];
extern uint64_t mmu_boot_user_l0[];
void exceptions_init(void);
int64_t psci_cpu_on(uint64_t mpidr, uint64_t entry_pa, uint64_t context);

/* Read by secondary_entry (smp.S) before the MMU is on: boot L0 PA, L1 PA,
 * stack VA, CpuLocal VA, CPU index. */
struct SmpMail {
  uint64_t l0_pa;
  uint64_t l1_pa;
  uint64_t sp_va;
  uint64_t self_va;
  uint64_t index;
};
SmpMail smp_mail;
}

int64_t smp_start_cpu(uint32_t index, CpuLocal* cpu, uintptr_t idle_top) {
  smp_mail.l0_pa = virt_to_phys(reinterpret_cast<uintptr_t>(mmu_boot_user_l0));
  smp_mail.l1_pa = virt_to_phys(reinterpret_cast<uintptr_t>(mmu_l1_table));
  smp_mail.sp_va = idle_top;
  smp_mail.self_va = reinterpret_cast<uint64_t>(cpu);
  smp_mail.index = index;
  cpu_dcache_clean_va(reinterpret_cast<uintptr_t>(&smp_mail));
  cpu_memory_barrier();

  uintptr_t entry_pa =
      virt_to_phys(reinterpret_cast<uintptr_t>(&secondary_entry));
  uint64_t mpidr = gic.cpu_mpidr(index);
  if (mpidr == ~uint64_t{0}) {
    return -2; /* PSCI_INVALID_PARAMS: no such target */
  }
  return psci_cpu_on(mpidr, entry_pa, index);
}

extern "C" void secondary_c_entry() {
  cpu_enable_fpu();
  mmu_drop_identity();
  exceptions_init();
  smp_secondary_main(this_cpu());
}
