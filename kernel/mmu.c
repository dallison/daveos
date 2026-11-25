#include "mmu.h"

#include <stdint.h>

/*
 * QEMU virt early map (4KB granule, 39-bit VA, level-1 1GiB blocks):
 *
 *   [0] 0x00000000-0x3fffffff  Device-nGnRnE  (UART, GIC, …)
 *   [1] 0x40000000-0x7fffffff  Normal WB      (kernel load + RAM)
 *
 * With the MMU off, all memory is Device-nGnRnE and DaveCC libc's unaligned
 * loads (e.g. in printf) fault. Mapping RAM as Normal fixes that.
 */

#define PTE_BLOCK (1ULL << 0)
#define PTE_ATTR_DEVICE (0ULL << 2)
#define PTE_ATTR_NORMAL (1ULL << 2)
#define PTE_AF (1ULL << 10)
#define PTE_ISH (3ULL << 8)
#define PTE_UXN (1ULL << 54)
#define PTE_PXN (1ULL << 53)

#define GiB (1ULL << 30)

extern uint64_t mmu_l1_table[];
void mmu_enable(uint64_t *l1_table);

void mmu_init(void) {
  uint64_t *l1 = mmu_l1_table;

  for (int i = 0; i < 512; i++) {
    l1[i] = 0;
  }

  /* MMIO / peripherals below RAM. */
  l1[0] = (0 * GiB) | PTE_BLOCK | PTE_AF | PTE_ISH | PTE_ATTR_DEVICE |
          PTE_UXN | PTE_PXN;

  /* Kernel image + RAM. Executable at EL1, not at EL0. */
  l1[1] = (1 * GiB) | PTE_BLOCK | PTE_AF | PTE_ISH | PTE_ATTR_NORMAL | PTE_UXN;

  mmu_enable(l1);
}
