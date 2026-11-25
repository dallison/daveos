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

extern "C" {
extern uint64_t mmu_empty_user_l1[];
void mmu_switch_ttbr0(uint64_t phys_l1);
}

namespace {

uint64_t* table_virt(uint64_t pte) {
  return reinterpret_cast<uint64_t*>(phys_to_virt(pte & PTE_ADDR_MASK));
}

uint64_t table_pte(uint64_t* table) {
  return virt_to_phys(reinterpret_cast<uintptr_t>(table)) | PTE_VALID |
         PTE_TABLE;
}

uint64_t* alloc_table() { return static_cast<uint64_t*>(Pmm::alloc()); }

uint64_t* walk_create(uint64_t* l1, uintptr_t va) {
  unsigned l1_index = static_cast<unsigned>((va >> 30) & 0x1ffu);
  unsigned l2_index = static_cast<unsigned>((va >> 21) & 0x1ffu);

  uint64_t l1e = l1[l1_index];
  uint64_t* l2;
  if ((l1e & (PTE_VALID | PTE_TABLE)) == (PTE_VALID | PTE_TABLE)) {
    l2 = table_virt(l1e);
  } else if (l1e & PTE_VALID) {
    return nullptr;
  } else {
    l2 = alloc_table();
    if (l2 == nullptr) {
      return nullptr;
    }
    l1[l1_index] = table_pte(l2);
  }

  uint64_t l2e = l2[l2_index];
  uint64_t* l3;
  if ((l2e & (PTE_VALID | PTE_TABLE)) == (PTE_VALID | PTE_TABLE)) {
    l3 = table_virt(l2e);
  } else if (l2e & PTE_VALID) {
    return nullptr;
  } else {
    l3 = alloc_table();
    if (l3 == nullptr) {
      return nullptr;
    }
    l2[l2_index] = table_pte(l3);
  }

  return l3;
}

void free_l3(uint64_t* l3) {
  for (unsigned i = 0; i < 512u; i++) {
    uint64_t e = l3[i];
    if ((e & (PTE_VALID | PTE_TABLE)) == PTE_PAGE) {
      Pmm::free(reinterpret_cast<void*>(phys_to_virt(e & PTE_ADDR_MASK)));
    }
  }
  Pmm::free(l3);
}

void free_l2(uint64_t* l2) {
  for (unsigned i = 0; i < 512u; i++) {
    uint64_t e = l2[i];
    if ((e & (PTE_VALID | PTE_TABLE)) == (PTE_VALID | PTE_TABLE)) {
      free_l3(table_virt(e));
    }
  }
  Pmm::free(l2);
}

unsigned pte_flags(uint64_t pte) {
  if ((pte & PTE_UXN) == 0) {
    return VMM_PAGE_RX_EL0;
  }
  if ((pte & (3ULL << 6)) == PTE_AP_EL0_RW) {
    return VMM_PAGE_RW_EL0;
  }
  return VMM_PAGE_R_EL0;
}

}  // namespace

void Vmm::init() {}

uint64_t* AddrSpace::kernel_l1() { return mmu_empty_user_l1; }

int AddrSpace::create() {
  uint64_t* table = alloc_table();
  if (table == nullptr) {
    return -1;
  }
  /* User TTBR0 only — no kernel identity clone (kernel lives on TTBR1). */
  l1 = table;
  return 0;
}

int AddrSpace::map_page(uintptr_t va, uintptr_t pa, unsigned flags) {
  if (l1 == nullptr) {
    return -1;
  }
  if ((va & (PAGE_SIZE - 1u)) != 0 || (pa & (PAGE_SIZE - 1u)) != 0) {
    return -1;
  }

  uint64_t* l3 = walk_create(l1, va);
  if (l3 == nullptr) {
    return -1;
  }

  unsigned l3_index = static_cast<unsigned>((va >> 12) & 0x1ffu);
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

int AddrSpace::clone_from(const AddrSpace& src) {
  if (src.l1 == nullptr) {
    return -1;
  }
  if (create() != 0) {
    return -1;
  }

  for (unsigned l1i = 0; l1i < 512u; l1i++) {
    uint64_t l1e = src.l1[l1i];
    if ((l1e & (PTE_VALID | PTE_TABLE)) != (PTE_VALID | PTE_TABLE)) {
      continue;
    }
    uint64_t* l2 = table_virt(l1e);
    for (unsigned l2i = 0; l2i < 512u; l2i++) {
      uint64_t l2e = l2[l2i];
      if ((l2e & (PTE_VALID | PTE_TABLE)) != (PTE_VALID | PTE_TABLE)) {
        continue;
      }
      uint64_t* l3 = table_virt(l2e);
      for (unsigned l3i = 0; l3i < 512u; l3i++) {
        uint64_t e = l3[l3i];
        if ((e & (PTE_VALID | PTE_TABLE)) != PTE_PAGE) {
          continue;
        }
        uintptr_t va = (static_cast<uintptr_t>(l1i) << 30) |
                       (static_cast<uintptr_t>(l2i) << 21) |
                       (static_cast<uintptr_t>(l3i) << 12);
        void* page = Pmm::alloc();
        if (page == nullptr) {
          destroy();
          return -1;
        }
        memcpy(page, reinterpret_cast<void*>(phys_to_virt(e & PTE_ADDR_MASK)),
               PAGE_SIZE);
        if (map_page(va, virt_to_phys(reinterpret_cast<uintptr_t>(page)),
                     pte_flags(e)) != 0) {
          Pmm::free(page);
          destroy();
          return -1;
        }
      }
    }
  }
  return 0;
}

void AddrSpace::destroy() {
  if (l1 == nullptr) {
    return;
  }

  for (unsigned i = 0u; i < 512u; i++) {
    uint64_t e = l1[i];
    if ((e & (PTE_VALID | PTE_TABLE)) == (PTE_VALID | PTE_TABLE)) {
      free_l2(table_virt(e));
    }
  }
  Pmm::free(l1);
  l1 = nullptr;
}

void AddrSpace::activate() const {
  if (l1 != nullptr) {
    mmu_switch_ttbr0(virt_to_phys(reinterpret_cast<uintptr_t>(l1)));
  }
}

void AddrSpace::activate_kernel() {
  mmu_switch_ttbr0(virt_to_phys(reinterpret_cast<uintptr_t>(mmu_empty_user_l1)));
}
