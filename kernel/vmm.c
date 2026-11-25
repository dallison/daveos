#include "vmm.h"

#include "pmm.h"

#include <stddef.h>
#include <stdint.h>

#define PTE_VALID (1ULL << 0)
#define PTE_TABLE (1ULL << 1) /* with VALID: table / page */
#define PTE_PAGE (PTE_VALID | PTE_TABLE)
#define PTE_ATTR_DEVICE (0ULL << 2)
#define PTE_ATTR_NORMAL (1ULL << 2)
#define PTE_AP_EL0_RW (1ULL << 6) /* AP=01 */
#define PTE_AP_EL0_RO (3ULL << 6) /* AP=11 */
#define PTE_AF (1ULL << 10)
#define PTE_ISH (3ULL << 8)
#define PTE_UXN (1ULL << 54)
#define PTE_PXN (1ULL << 53)

#define PTE_ADDR_MASK 0x000ffffffffff000ULL

extern uint64_t mmu_l1_table[];
void mmu_switch_ttbr0(uint64_t *l1);

static uint64_t *alloc_table(void) {
  return (uint64_t *)pmm_alloc();
}

static uint64_t *walk_create(uint64_t *l1, uintptr_t va) {
  unsigned l1_index = (unsigned)((va >> 30) & 0x1ffu);
  unsigned l2_index = (unsigned)((va >> 21) & 0x1ffu);

  uint64_t l1e = l1[l1_index];
  uint64_t *l2;
  if ((l1e & (PTE_VALID | PTE_TABLE)) == (PTE_VALID | PTE_TABLE)) {
    l2 = (uint64_t *)(uintptr_t)(l1e & PTE_ADDR_MASK);
  } else if (l1e & PTE_VALID) {
    /* Occupied by a block — cannot map a page here. */
    return NULL;
  } else {
    l2 = alloc_table();
    if (l2 == NULL) {
      return NULL;
    }
    l1[l1_index] = ((uint64_t)(uintptr_t)l2) | PTE_VALID | PTE_TABLE;
  }

  uint64_t l2e = l2[l2_index];
  uint64_t *l3;
  if ((l2e & (PTE_VALID | PTE_TABLE)) == (PTE_VALID | PTE_TABLE)) {
    l3 = (uint64_t *)(uintptr_t)(l2e & PTE_ADDR_MASK);
  } else if (l2e & PTE_VALID) {
    return NULL;
  } else {
    l3 = alloc_table();
    if (l3 == NULL) {
      return NULL;
    }
    l2[l2_index] = ((uint64_t)(uintptr_t)l3) | PTE_VALID | PTE_TABLE;
  }

  return l3;
}

static void free_l3(uint64_t *l3) {
  for (unsigned i = 0; i < 512u; i++) {
    uint64_t e = l3[i];
    if ((e & (PTE_VALID | PTE_TABLE)) == PTE_PAGE) {
      pmm_free((void *)(uintptr_t)(e & PTE_ADDR_MASK));
    }
  }
  pmm_free(l3);
}

static void free_l2(uint64_t *l2) {
  for (unsigned i = 0; i < 512u; i++) {
    uint64_t e = l2[i];
    if ((e & (PTE_VALID | PTE_TABLE)) == (PTE_VALID | PTE_TABLE)) {
      free_l3((uint64_t *)(uintptr_t)(e & PTE_ADDR_MASK));
    }
  }
  pmm_free(l2);
}

void vmm_init(void) {}

uint64_t *vmm_kernel_l1(void) { return mmu_l1_table; }

int vmm_user_create(AddrSpace *as) {
  if (as == NULL) {
    return -1;
  }
  uint64_t *l1 = alloc_table();
  if (l1 == NULL) {
    return -1;
  }

  /* Clone kernel identity blocks so EL1 keeps working on this TTBR0. */
  l1[0] = mmu_l1_table[0];
  l1[1] = mmu_l1_table[1];

  as->l1 = l1;
  return 0;
}

int vmm_map_page(AddrSpace *as, uintptr_t va, uintptr_t pa, unsigned flags) {
  if (as == NULL || as->l1 == NULL) {
    return -1;
  }
  if ((va & (PAGE_SIZE - 1u)) != 0 || (pa & (PAGE_SIZE - 1u)) != 0) {
    return -1;
  }

  uint64_t *l3 = walk_create(as->l1, va);
  if (l3 == NULL) {
    return -1;
  }

  unsigned l3_index = (unsigned)((va >> 12) & 0x1ffu);
  uint64_t pte = (pa & PTE_ADDR_MASK) | PTE_PAGE | PTE_AF | PTE_ISH |
                 PTE_ATTR_NORMAL;

  if (flags == VMM_PAGE_RX_EL0) {
    pte |= PTE_AP_EL0_RO | PTE_PXN;
  } else if (flags == VMM_PAGE_RW_EL0) {
    pte |= PTE_AP_EL0_RW | PTE_UXN | PTE_PXN;
  } else if (flags == VMM_PAGE_R_EL0) {
    pte |= PTE_AP_EL0_RO | PTE_UXN | PTE_PXN;
  } else {
    return -1;
  }

  l3[l3_index] = pte;
  return 0;
}

void vmm_destroy(AddrSpace *as) {
  if (as == NULL || as->l1 == NULL) {
    return;
  }

  /*
   * L1[0]/L1[1] are cloned kernel 1GiB blocks — do not free their targets.
   * User mappings live at L1[2+] as L2 table pointers.
   */
  for (unsigned i = 2u; i < 512u; i++) {
    uint64_t e = as->l1[i];
    if ((e & (PTE_VALID | PTE_TABLE)) == (PTE_VALID | PTE_TABLE)) {
      free_l2((uint64_t *)(uintptr_t)(e & PTE_ADDR_MASK));
    }
  }
  pmm_free(as->l1);
  as->l1 = NULL;
}

void vmm_activate(AddrSpace *as) {
  if (as != NULL && as->l1 != NULL) {
    mmu_switch_ttbr0(as->l1);
  }
}

void vmm_activate_kernel(void) { mmu_switch_ttbr0(mmu_l1_table); }
