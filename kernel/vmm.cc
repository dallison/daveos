#include "vmm.h"

#include "board.h"
#include "mmu.h"
#include "pmm.h"

#include <new>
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
#define PTE_SOFT_LOCKED (UINT64_C(1) << 58) /* mlock: private, no demand path */

#define PTE_ADDR_MASK UINT64_C(0x000ffffffffff000)
#define PTE_SOFT_MASK \
  (PTE_SOFT_COW | PTE_SOFT_WANT_RW | PTE_SOFT_SHARED | PTE_SOFT_LOCKED)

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
      "tlbi vale1is, %0\n\t"
      "dsb ish\n\t"
      "isb"
      :
      : "r"(page)
      : "memory");
}

void tlb_invalidate_all() {
  __asm__ __volatile__(
      "dsb ishst\n\t"
      "tlbi vmalle1is\n\t"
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
  } else if (flags == VMM_PAGE_NONE_EL0) {
    pte |= PTE_UXN | PTE_PXN; /* AP=00: no EL0 access */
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
  /* AP=00 is only PROT_NONE; fork must not give the child read access. */
  if ((pte & (UINT64_C(3) << 6)) == 0) {
    return VMM_PAGE_NONE_EL0;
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
  /* SHARED/LOCKED and COW are mutually exclusive. */
  if ((soft & (PTE_SOFT_SHARED | PTE_SOFT_LOCKED)) != 0) {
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

KStatus AddrSpace::protect_page(uintptr_t va, unsigned flags) {
  if (l1 == nullptr) {
    return kerr(KError::Inval);
  }
  uint64_t* l3 = walk_l3(l1, va);
  if (l3 == nullptr) {
    return kerr(KError::Inval);
  }
  unsigned l3_index = static_cast<unsigned>((va >> 12) & 0x1ffu);
  uint64_t e = l3[l3_index];
  if ((e & (PTE_VALID | PTE_TABLE)) != PTE_PAGE) {
    return kerr(KError::Inval);
  }
  uintptr_t pa = static_cast<uintptr_t>(e & PTE_ADDR_MASK);
  void* frame = reinterpret_cast<void*>(phys_to_virt(pa));
  /* Preserve SHARED/LOCKED; drop COW — mprotect implies a concrete mapping. */
  uint64_t soft = e & (PTE_SOFT_SHARED | PTE_SOFT_LOCKED);
  /*
   * Dropping COW without a private copy would install the shared zero page
   * (or any other multi-ref frame) as a concrete PTE. A later writable
   * mprotect — or encode_pte(RW) here — then dirties memory every future
   * anon mapping still expects to be zero.
   */
  if ((soft & PTE_SOFT_SHARED) == 0 &&
      (frame == pmm.zero_page() || pmm.refcount(frame) > 1)) {
    auto page = pmm.alloc(PageUse::User);
    if (!page) {
      return kerr(KError::Nomem);
    }
    memcpy(*page, frame, PAGE_SIZE);
    pmm.unref(frame);
    pa = virt_to_phys(reinterpret_cast<uintptr_t>(*page));
  }
  uint64_t pte = encode_pte(pa, flags, soft);
  if (pte == 0) {
    return kerr(KError::Inval);
  }
  l3[l3_index] = pte;
  tlb_invalidate_va(va);
  return kok();
}

KStatus AddrSpace::protect_range(uintptr_t va, size_t len, unsigned flags) {
  if (va + len < va) {
    return kerr(KError::Inval);
  }
  for (uintptr_t a = va; a < va + len; a += PAGE_SIZE) {
    if (auto st = protect_page(a, flags); !st) {
      return st;
    }
  }
  set_vma_prot(va, va + len, flags);
  return kok();
}

KStatus AddrSpace::map_anon(uintptr_t va, size_t len, unsigned flags,
                            bool locked) {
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
    uintptr_t pa = zpa;
    void* frame = pmm.zero_page();
    if (locked && flags == VMM_PAGE_RW_EL0) {
      /* Exclusive zeroed frame — no COW, already resident. */
      auto page = pmm.alloc(PageUse::User);
      if (!page) {
        unmap_range(va, a - va);
        return kerr(KError::Nomem);
      }
      memset(*page, 0, PAGE_SIZE);
      pa = virt_to_phys(reinterpret_cast<uintptr_t>(*page));
      soft = PTE_SOFT_LOCKED;
      frame = *page;
    } else if (flags == VMM_PAGE_RW_EL0) {
      soft = PTE_SOFT_COW | PTE_SOFT_WANT_RW;
      install = VMM_PAGE_RW_EL0; /* encode_pte forces RO when COW set */
    } else if (locked) {
      soft = PTE_SOFT_LOCKED;
    }
    uint64_t pte = encode_pte(pa, install, soft);
    if (pte == 0) {
      if (locked && flags == VMM_PAGE_RW_EL0 && frame != pmm.zero_page()) {
        pmm.free(frame);
      }
      unmap_range(va, a - va);
      return kerr(KError::Inval);
    }
    l3[l3_index] = pte;
    if (frame == pmm.zero_page()) {
      pmm.ref(pmm.zero_page());
    }
  }
  if (auto st = note_vma(va, va + len, flags, false); !st) {
    unmap_range(va, len);
    return st;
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
        if ((soft & PTE_SOFT_LOCKED) != 0) {
          /* Locked: eager private copy; parent stays privately writable. */
          pmm.unref(frame); /* drop the provisional share ref */
          auto page = pmm.alloc(PageUse::User);
          if (!page) {
            destroy();
            return kerr(KError::Nomem);
          }
          memcpy(*page, frame, PAGE_SIZE);
          uintptr_t new_pa = virt_to_phys(reinterpret_cast<uintptr_t>(*page));
          uint64_t child_soft = soft & ~static_cast<uint64_t>(PTE_SOFT_COW);
          child_pte = encode_pte(new_pa, intent, child_soft);
          if (child_pte == 0) {
            pmm.free(*page);
            destroy();
            return kerr(KError::Inval);
          }
          /* Parent PTE unchanged. */
        } else if ((soft & PTE_SOFT_SHARED) != 0) {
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
          if ((soft & PTE_SOFT_LOCKED) == 0) {
            pmm.unref(reinterpret_cast<void*>(
                phys_to_virt(child_pte & PTE_ADDR_MASK)));
          } else {
            pmm.free(reinterpret_cast<void*>(
                phys_to_virt(child_pte & PTE_ADDR_MASK)));
          }
          destroy();
          return kerr(KError::Nomem);
        }
        unsigned dst_i = static_cast<unsigned>((va >> 12) & 0x1ffu);
        dst_l3[dst_i] = child_pte;
      }
    }
  }
  tlb_invalidate_all();
  if (auto st = copy_vmas(src); !st) {
    destroy();
    return st;
  }
  return kok();
}

void AddrSpace::census(Census* out) const {
  *out = Census{};
  if (l1 == nullptr) {
    return;
  }
  out->table_pages++; /* L1 */
  for (unsigned i = 0u; i < 512u; i++) {
    uint64_t e1 = l1[i];
    if ((e1 & (PTE_VALID | PTE_TABLE)) != (PTE_VALID | PTE_TABLE)) {
      continue;
    }
    uint64_t* l2 = table_virt(e1);
    out->table_pages++;
    for (unsigned j = 0u; j < 512u; j++) {
      uint64_t e2 = l2[j];
      if ((e2 & (PTE_VALID | PTE_TABLE)) != (PTE_VALID | PTE_TABLE)) {
        continue;
      }
      uint64_t* l3 = table_virt(e2);
      out->table_pages++;
      for (unsigned k = 0u; k < 512u; k++) {
        uint64_t e3 = l3[k];
        if ((e3 & (PTE_VALID | PTE_TABLE)) != PTE_PAGE) {
          continue;
        }
        uintptr_t pa = static_cast<uintptr_t>(e3 & PTE_ADDR_MASK);
        if (pa == pmm.zero_page_phys()) {
          out->zero_pages++;
          continue;
        }
        void* frame = reinterpret_cast<void*>(phys_to_virt(pa));
        if (pmm.refcount(frame) > 1) {
          out->shared_pages++;
        } else {
          out->local_pages++;
        }
      }
    }
  }
}

void AddrSpace::destroy() {
  free_vmas();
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
  vmas_ = other.vmas_;
  other.l1 = nullptr;
  other.vmas_ = nullptr;
}

void AddrSpace::swap(AddrSpace& other) {
  uint64_t* tmp_l1 = l1;
  l1 = other.l1;
  other.l1 = tmp_l1;
  VmArea* tmp_vmas = vmas_;
  vmas_ = other.vmas_;
  other.vmas_ = tmp_vmas;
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
  /*
   * Exclusive private frames can be upgraded in place. The shared zero page
   * must never be — even with refs==1 (the permanent pin) — or every future
   * anon/COW mapping inherits the dirtied contents.
   */
  if (refs == 1 && old != pmm.zero_page()) {
    l3[l3_index] = encode_pte(e & PTE_ADDR_MASK, VMM_PAGE_RW_EL0, 0);
    tlb_invalidate_va(va);
    return kok();
  }
  auto page = pmm.alloc(PageUse::User);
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

KStatus AddrSpace::grow_stack(uintptr_t va, bool locked) {
  if (!stack_growable(va)) {
    return kerr(KError::Fault);
  }
  if (mapped(va)) {
    return kok();
  }
  return map_anon(va, PAGE_SIZE, VMM_PAGE_RW_EL0, locked);
}

VmmFault AddrSpace::handle_fault(uintptr_t far, uint64_t esr, VmPolicy policy) {
  uintptr_t va = far & ~(PAGE_SIZE - 1u);
  uint64_t* l3 = walk_l3(l1, va);
  unsigned l3_index = static_cast<unsigned>((va >> 12) & 0x1ffu);
  if (l3 == nullptr || (l3[l3_index] & (PTE_VALID | PTE_TABLE)) != PTE_PAGE) {
    if (!policy.allow_stack_grow) {
      return VmmFault::Fatal;
    }
    /* Unmapped: grow the high user stack if FAR is in the stack window. */
    if (grow_stack(va, policy.lock_future)) {
      return VmmFault::Handled;
    }
    return VmmFault::Fatal;
  }

  const bool is_write = pte_is_write(esr);
  if (!is_write) {
    /* Read/exec fault on a mapped page — permission or true bug. */
    return VmmFault::Fatal;
  }
  uint64_t e = l3[l3_index];
  if ((e & PTE_SOFT_LOCKED) != 0) {
    /* Locked pages must already be privately writable. */
    return VmmFault::Fatal;
  }
  if (!policy.allow_cow) {
    return VmmFault::Fatal;
  }
  if (!break_cow_pte(l3, l3_index, va)) {
    return VmmFault::Fatal;
  }
  return VmmFault::Handled;
}

KStatus AddrSpace::make_writable(uintptr_t va, VmPolicy policy) {
  if (!mapped(va)) {
    if (!policy.allow_stack_grow) {
      return kerr(KError::Fault);
    }
    if (auto st = grow_stack(va, policy.lock_future); !st) {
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
  if ((e & PTE_SOFT_LOCKED) != 0 || !policy.allow_cow) {
    return kerr(KError::Fault);
  }
  return break_cow_pte(l3, l3_index, va);
}

KStatus AddrSpace::lock_range(uintptr_t va, size_t len, size_t* newly_locked) {
  *newly_locked = 0;
  for (uintptr_t a = va; a < va + len; a += PAGE_SIZE) {
    if (!mapped(a)) {
      if (!stack_growable(a)) {
        return kerr(KError::Fault);
      }
      if (auto st = grow_stack(a, true); !st) {
        return st;
      }
      (*newly_locked)++;
      continue;
    }

    uint64_t* l3 = walk_l3(l1, a);
    if (l3 == nullptr) {
      return kerr(KError::Fault);
    }
    unsigned l3_index = static_cast<unsigned>((a >> 12) & 0x1ffu);
    uint64_t e = l3[l3_index];
    if ((e & (PTE_VALID | PTE_TABLE)) != PTE_PAGE) {
      return kerr(KError::Fault);
    }
    if ((e & PTE_SOFT_LOCKED) != 0) {
      continue;
    }

    /* Prefault: break COW so the page is privately resident. */
    if ((e & PTE_SOFT_COW) != 0 && (e & PTE_SOFT_WANT_RW) != 0) {
      if (auto st = break_cow_pte(l3, l3_index, a); !st) {
        return st;
      }
      e = l3[l3_index];
    } else if ((e & (UINT64_C(3) << 6)) != PTE_AP_EL0_RW &&
               (e & PTE_SOFT_WANT_RW) != 0) {
      if (auto st = break_cow_pte(l3, l3_index, a); !st) {
        return st;
      }
      e = l3[l3_index];
    }

    l3[l3_index] = (e & ~static_cast<uint64_t>(PTE_SOFT_COW)) | PTE_SOFT_LOCKED;
    tlb_invalidate_va(a);
    (*newly_locked)++;
  }
  return kok();
}

KStatus AddrSpace::unlock_range(uintptr_t va, size_t len, size_t* unlocked) {
  *unlocked = 0;
  for (uintptr_t a = va; a < va + len; a += PAGE_SIZE) {
    if (!mapped(a)) {
      continue;
    }
    uint64_t* l3 = walk_l3(l1, a);
    if (l3 == nullptr) {
      continue;
    }
    unsigned l3_index = static_cast<unsigned>((a >> 12) & 0x1ffu);
    uint64_t e = l3[l3_index];
    if ((e & (PTE_VALID | PTE_TABLE)) != PTE_PAGE) {
      continue;
    }
    if ((e & PTE_SOFT_LOCKED) == 0) {
      continue;
    }
    l3[l3_index] = e & ~static_cast<uint64_t>(PTE_SOFT_LOCKED);
    tlb_invalidate_va(a);
    (*unlocked)++;
  }
  return kok();
}

KStatus AddrSpace::lock_all_mapped(size_t* newly_locked) {
  *newly_locked = 0;
  for (unsigned l1i = 0; l1i < 512u; l1i++) {
    uint64_t l1e = l1[l1i];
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
        size_t n = 0;
        if (auto st = lock_range(va, PAGE_SIZE, &n); !st) {
          return st;
        }
        *newly_locked += n;
      }
    }
  }
  return kok();
}

KStatus AddrSpace::unlock_all_mapped(size_t* unlocked) {
  *unlocked = 0;
  for (unsigned l1i = 0; l1i < 512u; l1i++) {
    uint64_t l1e = l1[l1i];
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
        if ((e & PTE_SOFT_LOCKED) == 0) {
          continue;
        }
        uintptr_t va = (static_cast<uintptr_t>(l1i) << 30) |
                       (static_cast<uintptr_t>(l2i) << 21) |
                       (static_cast<uintptr_t>(l3i) << 12);
        l3[l3i] = e & ~static_cast<uint64_t>(PTE_SOFT_LOCKED);
        tlb_invalidate_va(va);
        (*unlocked)++;
      }
    }
  }
  return kok();
}

KStatus AddrSpace::commit_stack(size_t bytes, size_t* newly_locked) {
  *newly_locked = 0;
  if (bytes == 0) {
    return kok();
  }
  if (bytes > USER_STACK_MAX) {
    bytes = USER_STACK_MAX;
  }
  bytes = (bytes + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u);
  uintptr_t start = USER_STACK_TOP - bytes;
  if (start < USER_STACK_LIMIT) {
    start = USER_STACK_LIMIT;
    bytes = USER_STACK_TOP - start;
  }
  return lock_range(start, bytes, newly_locked);
}

void AddrSpace::for_each_mapped_range(VmRangeFn fn, void* arg) const {
  if (fn == nullptr || l1 == nullptr) {
    return;
  }
  bool have = false;
  VmMappedRange cur{};
  for (unsigned l1i = 0; l1i < 512u; l1i++) {
    uint64_t l1e = l1[l1i];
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
        unsigned prot = pte_intent_flags(e);
        bool shared = (e & PTE_SOFT_SHARED) != 0;
        if (have && cur.end == va && cur.prot == prot && cur.shared == shared) {
          cur.end = va + PAGE_SIZE;
          continue;
        }
        if (have && !fn(cur, arg)) {
          return;
        }
        cur.start = va;
        cur.end = va + PAGE_SIZE;
        cur.prot = prot;
        cur.shared = shared;
        have = true;
      }
    }
  }
  if (have) {
    (void)fn(cur, arg);
  }
}

void AddrSpace::free_vmas() {
  while (vmas_ != nullptr) {
    VmArea* n = vmas_->next;
    delete vmas_;
    vmas_ = n;
  }
}

KStatus AddrSpace::copy_vmas(const AddrSpace& src) {
  VmArea* tail = nullptr;
  for (VmArea* s = src.vmas_; s != nullptr; s = s->next) {
    auto* n = new (std::nothrow) VmArea{};
    if (n == nullptr) {
      return kerr(KError::Nomem);
    }
    n->start = s->start;
    n->end = s->end;
    n->prot = s->prot;
    n->shared = s->shared;
    if (tail == nullptr) {
      vmas_ = n;
    } else {
      tail->next = n;
    }
    tail = n;
  }
  return kok();
}

void AddrSpace::coalesce_vmas() {
  VmArea* v = vmas_;
  while (v != nullptr && v->next != nullptr) {
    VmArea* n = v->next;
    if (v->end == n->start && v->prot == n->prot && v->shared == n->shared) {
      v->end = n->end;
      v->next = n->next;
      delete n;
      continue;
    }
    v = v->next;
  }
}

KStatus AddrSpace::note_vma(uintptr_t start, uintptr_t end, unsigned prot,
                            bool shared) {
  if (end <= start || (start & (PAGE_SIZE - 1u)) != 0 ||
      (end & (PAGE_SIZE - 1u)) != 0) {
    return kerr(KError::Inval);
  }
  for (VmArea* v = vmas_; v != nullptr; v = v->next) {
    if (v->start <= start && v->end >= end && v->prot == prot &&
        v->shared == shared) {
      return kok();
    }
  }
  if (!forget_vma(start, end)) {
    return kerr(KError::Nomem);
  }
  auto* n = new (std::nothrow) VmArea{};
  if (n == nullptr) {
    return kerr(KError::Nomem);
  }
  n->start = start;
  n->end = end;
  n->prot = prot;
  n->shared = shared;
  VmArea** link = &vmas_;
  while (*link != nullptr && (*link)->start < start) {
    link = &(*link)->next;
  }
  n->next = *link;
  *link = n;
  coalesce_vmas();
  return kok();
}

bool AddrSpace::forget_vma(uintptr_t start, uintptr_t end) {
  if (end <= start) {
    return true;
  }
  VmArea** link = &vmas_;
  while (*link != nullptr) {
    VmArea* v = *link;
    if (v->end <= start) {
      link = &v->next;
      continue;
    }
    if (v->start >= end) {
      break;
    }
    if (v->start >= start && v->end <= end) {
      *link = v->next;
      delete v;
      continue;
    }
    if (v->start < start && v->end > end) {
      /* Keep both sides. On OOM leave this record unchanged. */
      auto* right = new (std::nothrow) VmArea{};
      if (right == nullptr) {
        return false;
      }
      right->start = end;
      right->end = v->end;
      right->prot = v->prot;
      right->shared = v->shared;
      right->next = v->next;
      v->end = start;
      v->next = right;
      return true;
    }
    if (v->start < start) {
      v->end = start;
      link = &v->next;
      continue;
    }
    v->start = end;
    link = &v->next;
  }
  return true;
}

void AddrSpace::set_vma_prot(uintptr_t start, uintptr_t end, unsigned prot) {
  VmArea* v = vmas_;
  while (v != nullptr && v->start < end) {
    if (v->end <= start || v->prot == prot) {
      v = v->next;
      continue;
    }
    if (v->start < start) {
      auto* right = new (std::nothrow) VmArea{};
      if (right == nullptr) {
        return;
      }
      right->start = start;
      right->end = v->end;
      right->prot = v->prot;
      right->shared = v->shared;
      right->next = v->next;
      v->end = start;
      v->next = right;
      v = right;
      continue;
    }
    if (v->end > end) {
      auto* right = new (std::nothrow) VmArea{};
      if (right == nullptr) {
        return;
      }
      right->start = end;
      right->end = v->end;
      right->prot = v->prot;
      right->shared = v->shared;
      right->next = v->next;
      v->end = end;
      v->prot = prot;
      v->next = right;
      break;
    }
    v->prot = prot;
    v = v->next;
  }
  coalesce_vmas();
}

void AddrSpace::for_each_vma(VmRangeFn fn, void* arg) const {
  for (VmArea* v = vmas_; v != nullptr; v = v->next) {
    VmMappedRange range{v->start, v->end, v->prot, v->shared};
    if (!fn(range, arg)) {
      return;
    }
  }
}
