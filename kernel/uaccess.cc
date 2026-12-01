#include "uaccess.h"

#include "board.h"
#include "pmm.h"
#include "process.h"
#include "vmm.h"

#include <stdint.h>
#include <string.h>

#define PTE_VALID (UINT64_C(1) << 0)
#define PTE_TABLE (UINT64_C(1) << 1)
#define PTE_PAGE (PTE_VALID | PTE_TABLE)
#define PTE_AP_MASK (UINT64_C(3) << 6)
#define PTE_AP_EL0_RW (UINT64_C(1) << 6) /* AP=01: EL0 read/write */
#define PTE_AP_EL0_RO (UINT64_C(3) << 6) /* AP=11: EL0 read-only */
#define PTE_ADDR_MASK UINT64_C(0x000ffffffffff000)

#define UACCESS_VA_MIN USER_VA_MIN
#define UACCESS_VA_MAX USER_VA_MAX

namespace {

KStatus user_range_ok(uintptr_t uaddr, size_t len) {
  if (len == 0) {
    return kok();
  }
  if (uaddr < UACCESS_VA_MIN || uaddr >= UACCESS_VA_MAX) {
    return kerr(KError::Inval);
  }
  if (uaddr + len < uaddr || uaddr + len > UACCESS_VA_MAX) {
    return kerr(KError::Inval);
  }
  return kok();
}

KStatus lookup_user_pte(AddrSpace* as, uintptr_t va, uint64_t* pte_out) {
  if (as == nullptr || as->l1 == nullptr || pte_out == nullptr) {
    return kerr(KError::Inval);
  }
  if (va < UACCESS_VA_MIN || va >= UACCESS_VA_MAX) {
    return kerr(KError::Fault);
  }

  unsigned l1_index = static_cast<unsigned>((va >> 30) & 0x1ffu);
  uint64_t l1e = as->l1[l1_index];
  if ((l1e & (PTE_VALID | PTE_TABLE)) != (PTE_VALID | PTE_TABLE)) {
    return kerr(KError::Fault);
  }

  uint64_t* l2 = reinterpret_cast<uint64_t*>(phys_to_virt(l1e & PTE_ADDR_MASK));
  unsigned l2_index = static_cast<unsigned>((va >> 21) & 0x1ffu);
  uint64_t l2e = l2[l2_index];
  if ((l2e & (PTE_VALID | PTE_TABLE)) != (PTE_VALID | PTE_TABLE)) {
    return kerr(KError::Fault);
  }

  uint64_t* l3 = reinterpret_cast<uint64_t*>(phys_to_virt(l2e & PTE_ADDR_MASK));
  unsigned l3_index = static_cast<unsigned>((va >> 12) & 0x1ffu);
  uint64_t l3e = l3[l3_index];
  if ((l3e & (PTE_VALID | PTE_TABLE)) != PTE_PAGE) {
    return kerr(KError::Fault);
  }

  *pte_out = l3e;
  return kok();
}

bool pte_readable(uint64_t pte) {
  uint64_t ap = pte & PTE_AP_MASK;
  return ap == PTE_AP_EL0_RW || ap == PTE_AP_EL0_RO;
}

bool pte_writable(uint64_t pte) {
  return (pte & PTE_AP_MASK) == PTE_AP_EL0_RW;
}

KStatus copy_user_page(AddrSpace* as, VmPolicy pol, uintptr_t uaddr, size_t len,
                       int to_user, void* kdst, const void* ksrc) {
  uint64_t pte = 0;
  if (auto st = lookup_user_pte(as, uaddr, &pte); !st) {
    /* Kernel copyout onto an unmapped stack page (e.g. signal frame). */
    uintptr_t page = uaddr & ~(PAGE_SIZE - 1u);
    if (as == nullptr || !pol.allow_stack_grow ||
        !as->grow_stack(page, pol.lock_future) ||
        !(st = lookup_user_pte(as, uaddr, &pte))) {
      return st;
    }
  }
  if (to_user) {
    if (ksrc == nullptr) {
      return kerr(KError::Fault);
    }
    if (!pte_writable(pte)) {
      /* COW pages are R/O until broken; break before the kernel store. */
      uintptr_t page = uaddr & ~(PAGE_SIZE - 1u);
      if (!as->make_writable(page, pol)) {
        return kerr(KError::Fault);
      }
      if (auto st = lookup_user_pte(as, uaddr, &pte); !st) {
        return st;
      }
      if (!pte_writable(pte)) {
        return kerr(KError::Fault);
      }
    }
  } else if (!pte_readable(pte) || kdst == nullptr) {
    return kerr(KError::Fault);
  }

  /*
   * Copy through the kernel mapping of the frame, not the user VA. memcpy
   * via TTBR0 user addresses breaks if a timer preempts a kernel thread that
   * temporarily activated a foreign AddrSpace (apply_aspace clears TTBR0 when
   * the thread has no Process) — that was the 0x82002000 SYNC during virtio
   * park. PA→KVA is independent of the live TTBR0.
   */
  uintptr_t pa = static_cast<uintptr_t>(pte & PTE_ADDR_MASK);
  size_t page_off = static_cast<size_t>(uaddr & (PAGE_SIZE - 1u));
  uint8_t* kpage = reinterpret_cast<uint8_t*>(phys_to_virt(pa)) + page_off;
  if (to_user) {
    memcpy(kpage, ksrc, len);
  } else {
    memcpy(kdst, kpage, len);
  }
  return kok();
}

KStatus copy_user(AddrSpace* as, VmPolicy pol, uintptr_t uaddr, size_t len,
                  int to_user, void* kdst, const void* ksrc) {
  if (len != 0 && ((to_user && ksrc == nullptr) ||
                   (!to_user && kdst == nullptr))) {
    return kerr(KError::Inval);
  }
  if (auto st = user_range_ok(uaddr, len); !st) {
    return st;
  }
  if (as == nullptr || as->l1 == nullptr) {
    return kerr(KError::Fault);
  }

  uint8_t* kd = static_cast<uint8_t*>(kdst);
  const uint8_t* ks = static_cast<const uint8_t*>(ksrc);
  while (len > 0) {
    size_t page_off = static_cast<size_t>(uaddr & (PAGE_SIZE - 1u));
    size_t chunk = PAGE_SIZE - page_off;
    if (chunk > len) {
      chunk = len;
    }
    if (auto st = copy_user_page(as, pol, uaddr, chunk, to_user, kd, ks); !st) {
      return st;
    }
    if (kd != nullptr) {
      kd += chunk;
    }
    if (ks != nullptr) {
      ks += chunk;
    }
    uaddr += chunk;
    len -= chunk;
  }
  return kok();
}

AddrSpace* current_as() {
  return Process::current != nullptr ? &Process::current->as : nullptr;
}

VmPolicy current_policy() {
  return Process::current != nullptr ? Process::current->vm_policy()
                                     : VmPolicy{};
}

}  // namespace

KStatus UAccess::copyin(void* dst, uintptr_t user_src, size_t len) {
  return copy_user(current_as(), current_policy(), user_src, len, 0, dst,
                   nullptr);
}

KStatus UAccess::copyout(uintptr_t user_dst, const void* src, size_t len) {
  return copy_user(current_as(), current_policy(), user_dst, len, 1, nullptr,
                   src);
}

KStatus UAccess::copyin_process(Process* p, void* dst, uintptr_t user_src,
                                size_t len) {
  if (p == nullptr) {
    return kerr(KError::Fault);
  }
  return copy_user(&p->as, p->vm_policy(), user_src, len, 0, dst, nullptr);
}

KStatus UAccess::copyout_process(Process* p, uintptr_t user_dst,
                                 const void* src, size_t len) {
  if (p == nullptr) {
    return kerr(KError::Fault);
  }
  return copy_user(&p->as, p->vm_policy(), user_dst, len, 1, nullptr, src);
}

KStatus UAccess::copyinstr(std::span<char> dst, uintptr_t user_src) {
  const size_t max = dst.size();
  for (size_t i = 0; i < max; i++) {
    char c = 0;
    if (auto st = copyin(&c, user_src + i, 1); !st) {
      return st;
    }
    dst[i] = c;
    if (c == '\0') {
      return kok();
    }
  }
  dst[max - 1] = '\0';
  return kerr(KError::Inval); /* not NUL-terminated within max */
}
