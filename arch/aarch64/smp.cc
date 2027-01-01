// AArch64 secondary-CPU bring-up.
//
// QEMU virt parks extra CPUs until PSCI CPU_ON. Raspberry Pi 4 firmware
// parks them on a spin-table (cpu-release-addr in the DTB). Both paths
// publish smp_mail, then secondary_entry turns the MMU on with the shared
// kernel L1, drops to EL1 if needed, jumps high, and enters C.

#include "smp.h"

#include "board.h"
#include "cpu.h"
#include "gic.h"
#include "mmu.h"
#include "thread.h"
#include "safety.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>

extern "C" {
extern uint64_t mmu_l1_table[];
extern uint64_t mmu_boot_user_l0[];
extern uintptr_t boot_dtb_pa;
void exceptions_init(void);
int64_t psci_cpu_on(uint64_t mpidr, uint64_t entry_pa, uint64_t context);
void maybe_drop_to_el1(void);

/* Read by secondary_entry (smp.S) before the MMU is on: boot L0 PA, L1 PA,
 * stack VA, CpuLocal VA, CPU index. */
struct SmpMail {
  uint64_t l0_pa;
  uint64_t l1_pa;
  uint64_t sp_va;
  uint64_t self_va;
  uint64_t index;
};
alignas(64) SmpMail smp_mail;
}

namespace {

constexpr uint32_t kFdtMagic = 0xd00dfeedu;
constexpr uint32_t kFdtBeginNode = 0x1u;
constexpr uint32_t kFdtEndNode = 0x2u;
constexpr uint32_t kFdtProp = 0x3u;
constexpr uint32_t kFdtNop = 0x4u;
constexpr uint32_t kFdtEnd = 0x9u;

/* Per logical CPU index: spin-table release PA, or 0 → use PSCI. */
uint64_t g_release_pa[kMaxCpus];
uint32_t g_fdt_cpus = 0;
bool g_probed = false;

uint32_t be32(const void* p) {
  const uint8_t* b = static_cast<const uint8_t*>(p);
  return (static_cast<uint32_t>(b[0]) << 24) |
         (static_cast<uint32_t>(b[1]) << 16) |
         (static_cast<uint32_t>(b[2]) << 8) | static_cast<uint32_t>(b[3]);
}

uint64_t be64(const void* p) {
  return (static_cast<uint64_t>(be32(p)) << 32) |
         static_cast<uint64_t>(be32(static_cast<const uint8_t*>(p) + 4));
}

size_t align4(size_t n) { return (n + 3u) & ~size_t{3}; }

const uint8_t* dtb_bytes(uintptr_t dtb_pa) {
  if (dtb_pa == 0) {
    dtb_pa = BOARD_FDT_FALLBACK_PHYS;
  }
  if (dtb_pa == 0) {
    return nullptr;
  }
  const uint8_t* hi = reinterpret_cast<const uint8_t*>(phys_to_virt(dtb_pa));
  if (be32(hi) == kFdtMagic) {
    return hi;
  }
  return nullptr;
}

bool name_is_cpus(const char* name) { return strcmp(name, "cpus") == 0; }

bool name_is_cpu(const char* name) {
  return strcmp(name, "cpu") == 0 || strncmp(name, "cpu@", 4) == 0;
}

void probe_cpus(uintptr_t dtb_pa) {
  if (g_probed) {
    return;
  }
  g_probed = true;
  memset(g_release_pa, 0, sizeof(g_release_pa));
  g_fdt_cpus = 0;

  const uint8_t* base = dtb_bytes(dtb_pa);
  if (base == nullptr) {
    return;
  }
  uint32_t totalsize = be32(base + 4);
  uint32_t off_struct = be32(base + 8);
  uint32_t off_strings = be32(base + 12);
  if (totalsize < 40 || off_struct >= totalsize || off_strings >= totalsize) {
    return;
  }

  const uint8_t* p = base + off_struct;
  const uint8_t* end = base + totalsize;
  const char* strings = reinterpret_cast<const char*>(base + off_strings);
  int depth = 0;
  int cpus_depth = -1;
  int cpu_depth = -1;
  uint32_t cpu_reg = 0;
  bool have_reg = false;
  uint64_t release = 0;
  bool have_release = false;
  bool method_spin = false;

  auto commit_cpu = [&]() {
    if (!have_reg || cpu_reg >= kMaxCpus) {
      return;
    }
    if (cpu_reg + 1 > g_fdt_cpus) {
      g_fdt_cpus = cpu_reg + 1;
    }
    if (method_spin && have_release) {
      g_release_pa[cpu_reg] = release;
    }
  };

  while (p + 4 <= end) {
    uint32_t token = be32(p);
    p += 4;
    if (token == kFdtNop) {
      continue;
    }
    if (token == kFdtEnd) {
      break;
    }
    if (token == kFdtBeginNode) {
      const char* name = reinterpret_cast<const char*>(p);
      size_t namelen = strlen(name) + 1;
      if (p + namelen > end) {
        break;
      }
      p += align4(namelen);
      depth++;
      if (depth == 2 && cpus_depth < 0 && name_is_cpus(name)) {
        cpus_depth = depth;
      } else if (cpus_depth == 2 && depth == 3 && name_is_cpu(name)) {
        cpu_depth = depth;
        cpu_reg = 0;
        have_reg = false;
        release = 0;
        have_release = false;
        method_spin = false;
      }
      continue;
    }
    if (token == kFdtEndNode) {
      if (depth == cpu_depth) {
        commit_cpu();
        cpu_depth = -1;
      }
      if (depth == cpus_depth) {
        cpus_depth = -1;
      }
      if (depth > 0) {
        depth--;
      }
      continue;
    }
    if (token != kFdtProp || p + 8 > end) {
      break;
    }
    uint32_t len = be32(p);
    uint32_t nameoff = be32(p + 4);
    p += 8;
    if (p + len > end || off_strings + nameoff >= totalsize) {
      break;
    }
    const char* pname = strings + nameoff;
    if (depth == cpu_depth) {
      if (strcmp(pname, "reg") == 0 && len >= 4) {
        cpu_reg = be32(p);
        have_reg = true;
      } else if (strcmp(pname, "cpu-release-addr") == 0) {
        if (len == 8) {
          release = be64(p);
          have_release = true;
        } else if (len == 4) {
          release = be32(p);
          have_release = true;
        }
      } else if (strcmp(pname, "enable-method") == 0 && len >= 1) {
        method_spin = strncmp(reinterpret_cast<const char*>(p), "spin-table",
                              10) == 0;
      }
    }
    p += align4(len);
  }
}

int64_t spin_table_cpu_on(uint32_t index, uintptr_t entry_pa) {
  uint64_t rel = g_release_pa[index];
  if (rel == 0) {
    printf("smp: cpu %u has no spin-table release addr\n", index);
    return -2;
  }
  volatile uint64_t* slot =
      reinterpret_cast<volatile uint64_t*>(phys_to_virt(rel));
  *slot = entry_pa;
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(slot), sizeof(uint64_t));
  cpu_memory_barrier();
  cpu_send_event();
  return 0;
}

}  // namespace

uint32_t smp_fdt_cpu_count() {
  probe_cpus(boot_dtb_pa);
  return g_fdt_cpus == 0 ? 1u : g_fdt_cpus;
}

int64_t smp_start_cpu(uint32_t index, CpuLocal* cpu, uintptr_t idle_top) {
  probe_cpus(boot_dtb_pa);

  smp_mail.l0_pa = virt_to_phys(reinterpret_cast<uintptr_t>(mmu_boot_user_l0));
  smp_mail.l1_pa = virt_to_phys(reinterpret_cast<uintptr_t>(mmu_l1_table));
  smp_mail.sp_va = idle_top;
  smp_mail.self_va = reinterpret_cast<uint64_t>(cpu);
  smp_mail.index = index;
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(&smp_mail),
                         sizeof(smp_mail));
  cpu_memory_barrier();

  uintptr_t entry_pa =
      virt_to_phys(reinterpret_cast<uintptr_t>(&secondary_entry));

  if (g_release_pa[index] != 0) {
    return spin_table_cpu_on(index, entry_pa);
  }

  uint64_t mpidr = gic.cpu_mpidr(index);
  if (mpidr == ~uint64_t{0}) {
    printf("smp: cpu %u: no MPIDR (GIC redistributor missing?)\n", index);
    return -2;
  }
  return psci_cpu_on(mpidr, entry_pa, index);
}

extern "C" void secondary_c_entry() {
  /* No printf here: the boot CPU may be spinning with the UART lock while
   * waiting for cpu->online. */
  cpu_enable_fpu();
  mmu_drop_identity();
  exceptions_init();
  if (kSafetyBuild) {
    cpu_sctlr_enable_wxn();
    cpu_sctlr_enable_stack_align();
  }
  smp_secondary_main(this_cpu());
}
