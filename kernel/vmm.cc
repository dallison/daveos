#include "vmm.h"

#include "board.h"
#include "mmu.h"
#include "pmm.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define PTE_VALID (UINT64_C(1) << 0)
#define PTE_TABLE (UINT64_C(1) << 1)
#define PTE_PAGE (PTE_VALID | PTE_TABLE)
#define PTE_ATTR_NORMAL (UINT64_C(1) << 2)
#define PTE_AP_EL0_RW (UINT64_C(1) << 6)
#define PTE_AP_EL0_RO (UINT64_C(3) << 6)
#define PTE_AF (UINT64_C(1) << 10)
#define PTE_ISH (UINT64_C(3) << 8)
#define PTE_UXN (UINT64_C(1) << 54)
#define PTE_PXN (UINT64_C(1) << 53)

/* Stage-1 IGNORED bits used as software markers. */
#define PTE_SOFT_COW (UINT64_C(1) << 55)
#define PTE_SOFT_WANT_RW (UINT64_C(1) << 56)
#define PTE_SOFT_SHARED (UINT64_C(1) << 57) /* MAP_SHARED: no COW on fork */

#define PTE_ADDR_MASK UINT64_C(0x000ffffffffff000)
#define PTE_SOFT_MASK (PTE_SOFT_COW | PTE_SOFT_WANT_RW | PTE_SOFT_SHARED)

#define ESR_EC_IABT_LOWER 0x20u
#define ESR_EC_DABT_LOWER 0x24u
#define ESR_ISS_WNR (UINT64_C(1) << 6)

extern "C" {
extern uint64_t mmu_empty_user_l1[];
}

namespace {

uint64_t* table_virt(uint64_t pte) {
  return reinterpret_cast<uint64_t*>(phys_to_virt(pte & PTE_ADDR_MASK));
}

uint64_t table_pte(uint64_t* table) {
  return virt_to_phys(reinterpret_cast<uintptr_t>(table)) | PTE_VALID |
         PTE_TABLE;
}

uint64_t* alloc_table() {
  auto page = pmm.alloc();
  if (!page) {
    return nullptr;
  }
  return static_cast<uint64_t*>(*page);
}

void tlb_invalidate_va(uintptr_t va) {
  uint64_t page = va >> 12;
  __asm__ __volatile__(
      "dsb ishst\n\t"
      "tlbi vale1, %0\n\t"
      "dsb ish\n\t"
      "isb"
      :
      : "r"(page)
      : "memory");
}

void tlb_invalidate_all() {
  __asm__ __volatile__(
      "dsb ishst\n\t"
      "tlbi vmalle1\n\t"
      "dsb ish\n\t"
      "isb"
      :
      :
      : "memory");
}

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

uint64_t* walk_l3(uint64_t* l1, uintptr_t va) {
  if (l1 == nullptr) {
    return nullptr;
  }
  unsigned l1_index = static_cast<unsigned>((va >> 30) & 0x1ffu);
  uint64_t l1e = l1[l1_index];
  if ((l1e & (PTE_VALID | PTE_TABLE)) != (PTE_VALID | PTE_TABLE)) {
    return nullptr;
  }
  uint64_t* l2 = table_virt(l1e);
  unsigned l2_index = static_cast<unsigned>((va >> 21) & 0x1ffu);
  uint64_t l2e = l2[l2_index];
  if ((l2e & (PTE_VALID | PTE_TABLE)) != (PTE_VALID | PTE_TABLE)) {
    return nullptr;
  }
  return table_virt(l2e);
}

void free_l3(uint64_t* l3) {
  for (unsigned i = 0; i < 512u; i++) {
    uint64_t e = l3[i];
    if ((e & (PTE_VALID | PTE_TABLE)) == PTE_PAGE) {
      pmm.unref(reinterpret_cast<void*>(phys_to_virt(e & PTE_ADDR_MASK)));
    }
  }
  pmm.free(l3);
}

void free_l2(uint64_t* l2) {
  for (unsigned i = 0; i < 512u; i++) {
    uint64_t e = l2[i];
    if ((e & (PTE_VALID | PTE_TABLE)) == (PTE_VALID | PTE_TABLE)) {
      free_l3(table_virt(e));
    }
  }
  pmm.free(l2);
}

uint64_t encode_pte(uintptr_t pa, unsigned flags, uint64_t soft) {
  uint64_t pte =
      (pa & PTE_ADDR_MASK) | PTE_PAGE | PTE_AF | PTE_ISH | PTE_ATTR_NORMAL;
  /* COW pages are always installed R/O until a write fault breaks them. */
  const bool cow = (soft & PTE_SOFT_COW) != 0;
  if (flags == VMM_PAGE_RX_EL0) {
    pte |= PTE_AP_EL0_RO | PTE_PXN;
  } else if (flags == VMM_PAGE_RW_EL0) {
    if (cow) {
      pte |= PTE_AP_EL0_RO | PTE_UXN | PTE_PXN;
    } else {
      pte |= PTE_AP_EL0_RW | PTE_UXN | PTE_PXN;
    }
  } else if (flags == VMM_PAGE_R_EL0) {
    pte |= PTE_AP_EL0_RO | PTE_UXN | PTE_PXN;
  } else {
    return 0;
  }
  return pte | (soft & PTE_SOFT_MASK);
}

unsigned pte_intent_flags(uint64_t pte) {
  if ((pte & PTE_SOFT_WANT_RW) != 0) {
    return VMM_PAGE_RW_EL0;
  }
  if ((pte & PTE_UXN) == 0) {
    return VMM_PAGE_RX_EL0;
  }
  if ((pte & (UINT64_C(3) << 6)) == PTE_AP_EL0_RW) {
    return VMM_PAGE_RW_EL0;
  }
  return VMM_PAGE_R_EL0;
}

bool pte_is_write(uint64_t esr) {
  unsigned ec = static_cast<unsigned>((esr >> 26) & 0x3fu);
  if (ec != ESR_EC_DABT_LOWER) {
    return false;
  }
  return (esr & ESR_ISS_WNR) != 0;
}

}  // namespace

void Vmm::init() {}

uint64_t* AddrSpace::kernel_l1() { return mmu_empty_user_l1; }

KStatus AddrSpace::create() {
  uint64_t* table = alloc_table();
  if (table == nullptr) {
    return kerr(KError::Nomem);
  }
  /* User TTBR0 only — no kernel identity clone (kernel lives on TTBR1). */
  l1 = table;
  return kok();
}

KStatus AddrSpace::map_page(uintptr_t va, uintptr_t pa, unsigned flags,
                            uint64_t soft) {
  uint64_t* l3 = walk_create(l1, va);
  if (l3 == nullptr) {
    return kerr(KError::Nomem);
  }

  unsigned l3_index = static_cast<unsigned>((va >> 12) & 0x1ffu);
  /* SHARED and COW are mutually exclusive. */
  if ((soft & PTE_SOFT_SHARED) != 0) {
    soft &= ~static_cast<uint64_t>(PTE_SOFT_COW);
  }
  uint64_t pte = encode_pte(pa, flags, soft);
  if (pte == 0) {
    return kerr(KError::Inval);
  }

  if (l3[l3_index] & PTE_VALID) {
    return kerr(KError::Exist);
  }
  l3[l3_index] = pte;
  return kok();
}

bool AddrSpace::mapped(uintptr_t va) const {
  if ((va & (PAGE_SIZE - 1u)) != 0) {
    return false;
  }
  uint64_t* l3 = walk_l3(l1, va);
  if (l3 == nullptr) {
    return false;
  }
  unsigned l3_index = static_cast<unsigned>((va >> 12) & 0x1ffu);
  return (l3[l3_index] & (PTE_VALID | PTE_TABLE)) == PTE_PAGE;
}

void AddrSpace::unmap_page(uintptr_t va) {
  if (l1 == nullptr) {
    return;
  }
  uint64_t* l3 = walk_l3(l1, va);
  if (l3 == nullptr) {
    return;
  }
  unsigned l3_index = static_cast<unsigned>((va >> 12) & 0x1ffu);
  uint64_t e = l3[l3_index];
  if ((e & (PTE_VALID | PTE_TABLE)) != PTE_PAGE) {
    return;
  }
  pmm.unref(reinterpret_cast<void*>(phys_to_virt(e & PTE_ADDR_MASK)));
  l3[l3_index] = 0;
  tlb_invalidate_va(va);
}

KStatus AddrSpace::map_anon(uintptr_t va, size_t len, unsigned flags) {
  if (va + len < va) {
    return kerr(KError::Inval);
  }
  for (uintptr_t a = va; a < va + len; a += PAGE_SIZE) {
    if (mapped(a)) {
      return kerr(KError::Exist);
    }
  }

  uintptr_t zpa = pmm.zero_page_phys();
  for (uintptr_t a = va; a < va + len; a += PAGE_SIZE) {
    uint64_t* l3 = walk_create(l1, a);
    if (l3 == nullptr) {
      unmap_range(va, a - va);
      return kerr(KError::Nomem);
    }
    unsigned l3_index = static_cast<unsigned>((a >> 12) & 0x1ffu);
    uint64_t soft = 0;
    unsigned install = flags;
    if (flags == VMM_PAGE_RW_EL0) {
      soft = PTE_SOFT_COW | PTE_SOFT_WANT_RW;
      install = VMM_PAGE_RW_EL0; /* encode_pte forces RO when COW set */
    }
    uint64_t pte = encode_pte(zpa, install, soft);
    if (pte == 0) {
      unmap_range(va, a - va);
      return kerr(KError::Inval);
    }
    l3[l3_index] = pte;
    pmm.ref(pmm.zero_page());
  }
  return kok();
}

void AddrSpace::unmap_range(uintptr_t va, size_t len) {
  for (uintptr_t a = va; a < va + len; a += PAGE_SIZE) {
    unmap_page(a);
  }
}

KStatus AddrSpace::clone_from(AddrSpace& src) {
  contract_assert(src.l1 != nullptr);
  if (auto st = create(); !st) {
    return st;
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

        unsigned intent = pte_intent_flags(e);
        uint64_t soft = e & PTE_SOFT_MASK;
        void* frame =
            reinterpret_cast<void*>(phys_to_virt(e & PTE_ADDR_MASK));
        pmm.ref(frame);

        uint64_t child_pte;
        if ((soft & PTE_SOFT_SHARED) != 0) {
          /* MAP_SHARED: keep RW in both parent and child. */
          child_pte = encode_pte(e & PTE_ADDR_MASK, intent, soft);
          if (child_pte == 0) {
            pmm.unref(frame);
            destroy();
            return kerr(KError::Inval);
          }
          /* Parent PTE already shared; leave it alone. */
        } else {
          /* Writable (or intended-writable) pages become COW-shared. */
          if (intent == VMM_PAGE_RW_EL0) {
            soft |= PTE_SOFT_COW | PTE_SOFT_WANT_RW;
          } else if ((e & (UINT64_C(3) << 6)) == PTE_AP_EL0_RW) {
            soft |= PTE_SOFT_COW | PTE_SOFT_WANT_RW;
            intent = VMM_PAGE_RW_EL0;
          }
          child_pte = encode_pte(e & PTE_ADDR_MASK, intent, soft);
          if (child_pte == 0) {
            pmm.unref(frame);
            destroy();
            return kerr(KError::Inval);
          }
          /* Write-protect parent in place. */
          l3[l3i] = child_pte;
        }

        uint64_t* dst_l3 = walk_create(l1, va);
        if (dst_l3 == nullptr) {
          pmm.unref(frame);
          destroy();
          return kerr(KError::Nomem);
        }
        unsigned dst_i = static_cast<unsigned>((va >> 12) & 0x1ffu);
        dst_l3[dst_i] = child_pte;
      }
    }
  }
  tlb_invalidate_all();
  return kok();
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
  pmm.free(l1);
  l1 = nullptr;
}

void AddrSpace::take_from(AddrSpace& other) {
  destroy();
  l1 = other.l1;
  other.l1 = nullptr;
}

void AddrSpace::activate() const {
  if (l1 != nullptr) {
    mmu.switch_user_ttbr(virt_to_phys(reinterpret_cast<uintptr_t>(l1)));
  }
}

void AddrSpace::activate_kernel() {
  mmu.switch_user_ttbr(
      virt_to_phys(reinterpret_cast<uintptr_t>(mmu_empty_user_l1)));
}

namespace {

KStatus break_cow_pte(uint64_t* l3, unsigned l3_index, uintptr_t va) {
  uint64_t e = l3[l3_index];
  if ((e & PTE_SOFT_COW) == 0 || (e & PTE_SOFT_WANT_RW) == 0) {
    return kerr(KError::Fault);
  }
  void* old = reinterpret_cast<void*>(phys_to_virt(e & PTE_ADDR_MASK));
  uint16_t refs = pmm.refcount(old);
  if (refs == 1) {
    l3[l3_index] = encode_pte(e & PTE_ADDR_MASK, VMM_PAGE_RW_EL0, 0);
    tlb_invalidate_va(va);
    return kok();
  }
  auto page = pmm.alloc();
  if (!page) {
    return kerr(KError::Nomem);
  }
  memcpy(*page, old, PAGE_SIZE);
  uintptr_t new_pa = virt_to_phys(reinterpret_cast<uintptr_t>(*page));
  l3[l3_index] = encode_pte(new_pa, VMM_PAGE_RW_EL0, 0);
  pmm.unref(old);
  tlb_invalidate_va(va);
  return kok();
}

}  // namespace

bool AddrSpace::stack_growable(uintptr_t va) {
  return va >= USER_STACK_LIMIT && va < USER_STACK_TOP;
}

KStatus AddrSpace::grow_stack(uintptr_t va) {
  if (!stack_growable(va)) {
    return kerr(KError::Fault);
  }
  if (mapped(va)) {
    return kok();
  }
  return map_anon(va, PAGE_SIZE, VMM_PAGE_RW_EL0);
}

VmmFault AddrSpace::handle_fault(uintptr_t far, uint64_t esr) {
  uintptr_t va = far & ~(PAGE_SIZE - 1u);
  uint64_t* l3 = walk_l3(l1, va);
  unsigned l3_index = static_cast<unsigned>((va >> 12) & 0x1ffu);
  if (l3 == nullptr || (l3[l3_index] & (PTE_VALID | PTE_TABLE)) != PTE_PAGE) {
    /* Unmapped: grow the high user stack if FAR is in the stack window. */
    if (grow_stack(va)) {
      return VmmFault::Handled;
    }
    return VmmFault::Fatal;
  }

  const bool is_write = pte_is_write(esr);
  if (!is_write) {
    /* Read/exec fault on a mapped page — permission or true bug. */
    return VmmFault::Fatal;
  }
  if (!break_cow_pte(l3, l3_index, va)) {
    return VmmFault::Fatal;
  }
  return VmmFault::Handled;
}

KStatus AddrSpace::make_writable(uintptr_t va) {
  if (!mapped(va)) {
    if (auto st = grow_stack(va); !st) {
      return st;
    }
  }
  uint64_t* l3 = walk_l3(l1, va);
  if (l3 == nullptr) {
    return kerr(KError::Fault);
  }
  unsigned l3_index = static_cast<unsigned>((va >> 12) & 0x1ffu);
  uint64_t e = l3[l3_index];
  if ((e & (PTE_VALID | PTE_TABLE)) != PTE_PAGE) {
    return kerr(KError::Fault);
  }
  if ((e & (UINT64_C(3) << 6)) == PTE_AP_EL0_RW) {
    return kok();
  }
  return break_cow_pte(l3, l3_index, va);
}
