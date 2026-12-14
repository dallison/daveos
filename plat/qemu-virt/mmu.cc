#include "board.h"
#include "mmu.h"

#include <stdint.h>
#include <string.h>

/*
 * Shared L1 for TTBR1 (high half) and, via boot L0[0], early TTBR0 identity:
 *
 *   L1[0]     PA 0x00000000–0x3fffffff  Device (UART, GIC, …)
 *   L1[1…]    PA ≥ 0x40000000           Normal WB (kernel + PMM)
 *
 * TCR is asymmetric: T0SZ=16 (48-bit user, L0 root) and T1SZ=25 (39-bit
 * kernel half, L1 root). Each L1 block is 1 GiB. After
 * mmu_jump_higher_half(), TTBR0 switches to an empty user L0 so EL0/EL1
 * low VAs no longer hit identity maps.
 */

#define PTE_BLOCK (UINT64_C(1) << 0)
#define PTE_ATTR_DEVICE (UINT64_C(0) << 2)
#define PTE_ATTR_NORMAL (UINT64_C(1) << 2)
#define PTE_AF (UINT64_C(1) << 10)
#define PTE_ISH (UINT64_C(3) << 8)
#define PTE_UXN (UINT64_C(1) << 54)
#define PTE_PXN (UINT64_C(1) << 53)

#define GiB (UINT64_C(1) << 30)

#define PTE_TABLE ((UINT64_C(1) << 0) | (UINT64_C(1) << 1))

extern "C" {
extern uint64_t mmu_l1_table[];
extern uint64_t mmu_boot_user_l0[];
extern uint64_t mmu_empty_user_l1[];
void mmu_enable(uint64_t phys_ttbr0_l0, uint64_t phys_ttbr1_l1);
void mmu_switch_ttbr0(uint64_t phys_l0);
void mmu_clean_page(uint64_t page_pa);
}

void Mmu::init() {
  /*
   * Still running at a physical PC: adrp of high-linked symbols yields the
   * physical address (PC-relative), so these pointers are PAs — do not
   * virt_to_phys them or TTBR gets KERNEL_VA_BASE subtracted twice.
   *
   * Enable with identity+high on TTBR0/TTBR1, but stay at a physical PC.
   * boot.S jumps to the high half, then calls mmu_drop_identity().
   */
  uint64_t* l1 = mmu_l1_table;
  uint64_t* l0 = mmu_boot_user_l0;
  uint64_t* empty = mmu_empty_user_l1;

  for (int i = 0; i < 512; i++) {
    l1[i] = 0;
    l0[i] = 0;
  }

  /* MMIO — EL1 only. */
  l1[0] = (0 * GiB) | PTE_BLOCK | PTE_AF | PTE_ISH | PTE_ATTR_DEVICE | PTE_UXN |
          PTE_PXN;

  /*
   * Kernel + PMM RAM. Index = PA / 1GiB. qemu-virt RAM starts at 1 GiB
   * (0x40000000); map contiguous Normal blocks through BOARD_RAM_MAP_MAX.
   */
  const uint64_t first = BOARD_RAM_BASE_PHYS / GiB;
  const uint64_t nblocks =
      (BOARD_RAM_MAP_MAX + GiB - 1u) / GiB;
  for (uint64_t i = 0; i < nblocks; i++) {
    uint64_t idx = first + i;
    if (idx >= 512u) {
      break;
    }
    l1[idx] = (idx * GiB) | PTE_BLOCK | PTE_AF | PTE_ISH | PTE_ATTR_NORMAL |
              PTE_UXN;
  }

  /*
   * PCIe ECAM (config space) is above RAM and was unmapped. Map its 1 GiB
   * block as device memory so config reads and writes are not cached.
   */
  l1[BOARD_PCIE_ECAM_BASE_PHYS / GiB] =
      ((BOARD_PCIE_ECAM_BASE_PHYS / GiB) * GiB) | PTE_BLOCK | PTE_AF | PTE_ISH |
      PTE_ATTR_DEVICE | PTE_UXN | PTE_PXN;

  /* L0[0] covers VA 0..512 GiB and points at the shared L1. */
  l0[0] = reinterpret_cast<uintptr_t>(l1) | PTE_TABLE;

  memset(empty, 0, 4096);
  mmu_clean_page(reinterpret_cast<uintptr_t>(empty));

  mmu_enable(reinterpret_cast<uintptr_t>(l0), reinterpret_cast<uintptr_t>(l1));
}

void Mmu::drop_identity() {
  switch_user_ttbr(
      virt_to_phys(reinterpret_cast<uintptr_t>(mmu_empty_user_l1)));
}

void Mmu::switch_user_ttbr(uint64_t phys_l1) { mmu_switch_ttbr0(phys_l1); }

Mmu mmu;

extern "C" void mmu_init(void) { mmu.init(); }

extern "C" void mmu_drop_identity(void) { mmu.drop_identity(); }
