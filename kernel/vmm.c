#include "vmm.h"

#include "board.h"
#include "pmm.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define PTE_VALID (1ULL << 0)
#define PTE_TABLE (1ULL << 1)
#define PTE_PAGE (PTE_VALID | PTE_TABLE)
#define PTE_ATTR_NORMAL (1ULL << 2)
#define PTE_AP_EL0_RW (1ULL << 6)
#define PTE_AP_EL0_RO (3ULL << 6)
#define PTE_AF (1ULL << 10)
#define PTE_ISH (3ULL << 8)
#define PTE_UXN (1ULL << 54)
#define PTE_PXN (1ULL << 53)

#define PTE_ADDR_MASK 0x000ffffffffff000ULL

extern uint64_t mmu_empty_user_l1[];
void mmu_switch_ttbr0(uint64_t phys_l1);

static uint64_t *table_virt(uint64_t pte) {
  return (uint64_t *)phys_to_virt(pte & PTE_ADDR_MASK);
}

static uint64_t table_pte(uint64_t *table) {
  return virt_to_phys((uintptr_t)table) | PTE_VALID | PTE_TABLE;
}

static uint64_t *alloc_table(void) {
  return (uint64_t *)pmm_alloc();
}

static uint64_t *walk_create(uint64_t *l1, uintptr_t va) {
  unsigned l1_index = (unsigned)((va >> 30) & 0x1ffu);
  unsigned l2_index = (unsigned)((va >> 21) & 0x1ffu);

  uint64_t l1e = l1[l1_index];
  uint64_t *l2;
  if ((l1e & (PTE_VALID | PTE_TABLE)) == (PTE_VALID | PTE_TABLE)) {
    l2 = table_virt(l1e);
  } else if (l1e & PTE_VALID) {
    return NULL;
  } else {
    l2 = alloc_table();
    if (l2 == NULL) {
      return NULL;
    }
    l1[l1_index] = table_pte(l2);
  }

  uint64_t l2e = l2[l2_index];
  uint64_t *l3;
  if ((l2e & (PTE_VALID | PTE_TABLE)) == (PTE_VALID | PTE_TABLE)) {
    l3 = table_virt(l2e);
  } else if (l2e & PTE_VALID) {
    return NULL;
  } else {
    l3 = alloc_table();
    if (l3 == NULL) {
      return NULL;
    }
    l2[l2_index] = table_pte(l3);
  }

  return l3;
}

static void free_l3(uint64_t *l3) {
  for (unsigned i = 0; i < 512u; i++) {
    uint64_t e = l3[i];
    if ((e & (PTE_VALID | PTE_TABLE)) == PTE_PAGE) {
      pmm_free((void *)phys_to_virt(e & PTE_ADDR_MASK));
    }
  }
  pmm_free(l3);
}

static void free_l2(uint64_t *l2) {
  for (unsigned i = 0; i < 512u; i++) {
    uint64_t e = l2[i];
    if ((e & (PTE_VALID | PTE_TABLE)) == (PTE_VALID | PTE_TABLE)) {
      free_l3(table_virt(e));
    }
  }
  pmm_free(l2);
}

void vmm_init(void) {}

uint64_t *vmm_kernel_l1(void) { return mmu_empty_user_l1; }

int vmm_user_create(AddrSpace *as) {
  if (as == NULL) {
    return -1;
  }
  uint64_t *l1 = alloc_table();
  if (l1 == NULL) {
    return -1;
  }
  /* User TTBR0 only — no kernel identity clone (kernel lives on TTBR1). */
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

static unsigned pte_flags(uint64_t pte) {
  if ((pte & PTE_UXN) == 0) {
    return VMM_PAGE_RX_EL0;
  }
  if ((pte & (3ULL << 6)) == PTE_AP_EL0_RW) {
    return VMM_PAGE_RW_EL0;
  }
  return VMM_PAGE_R_EL0;
}

int vmm_clone(AddrSpace *dst, const AddrSpace *src) {
  if (dst == NULL || src == NULL || src->l1 == NULL) {
    return -1;
  }
  if (vmm_user_create(dst) != 0) {
    return -1;
  }

  for (unsigned l1i = 0; l1i < 512u; l1i++) {
    uint64_t l1e = src->l1[l1i];
    if ((l1e & (PTE_VALID | PTE_TABLE)) != (PTE_VALID | PTE_TABLE)) {
      continue;
    }
    uint64_t *l2 = table_virt(l1e);
    for (unsigned l2i = 0; l2i < 512u; l2i++) {
      uint64_t l2e = l2[l2i];
      if ((l2e & (PTE_VALID | PTE_TABLE)) != (PTE_VALID | PTE_TABLE)) {
        continue;
      }
      uint64_t *l3 = table_virt(l2e);
      for (unsigned l3i = 0; l3i < 512u; l3i++) {
        uint64_t e = l3[l3i];
        if ((e & (PTE_VALID | PTE_TABLE)) != PTE_PAGE) {
          continue;
        }
        uintptr_t va = ((uintptr_t)l1i << 30) | ((uintptr_t)l2i << 21) |
                       ((uintptr_t)l3i << 12);
        void *page = pmm_alloc();
        if (page == NULL) {
          vmm_destroy(dst);
          return -1;
        }
        memcpy(page, (void *)phys_to_virt(e & PTE_ADDR_MASK), PAGE_SIZE);
        if (vmm_map_page(dst, va, virt_to_phys((uintptr_t)page),
                         pte_flags(e)) != 0) {
          pmm_free(page);
          vmm_destroy(dst);
          return -1;
        }
      }
    }
  }
  return 0;
}

void vmm_destroy(AddrSpace *as) {
  if (as == NULL || as->l1 == NULL) {
    return;
  }

  for (unsigned i = 0u; i < 512u; i++) {
    uint64_t e = as->l1[i];
    if ((e & (PTE_VALID | PTE_TABLE)) == (PTE_VALID | PTE_TABLE)) {
      free_l2(table_virt(e));
    }
  }
  pmm_free(as->l1);
  as->l1 = NULL;
}

void vmm_activate(AddrSpace *as) {
  if (as != NULL && as->l1 != NULL) {
    mmu_switch_ttbr0(virt_to_phys((uintptr_t)as->l1));
  }
}

void vmm_activate_kernel(void) {
  mmu_switch_ttbr0(virt_to_phys((uintptr_t)mmu_empty_user_l1));
}
