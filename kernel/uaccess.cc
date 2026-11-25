#include "uaccess.h"

#include "board.h"
#include "pmm.h"
#include "process.h"
#include "vmm.h"

#include <stdint.h>
#include <string.h>

#define PTE_VALID (1ULL << 0)
#define PTE_TABLE (1ULL << 1)
#define PTE_PAGE (PTE_VALID | PTE_TABLE)
#define PTE_AP_MASK (3ULL << 6)
#define PTE_AP_EL0_RW (1ULL << 6) /* AP=01: EL0 read/write */
#define PTE_AP_EL0_RO (3ULL << 6) /* AP=11: EL0 read-only */
#define PTE_ADDR_MASK 0x000ffffffffff000ULL

/* User mappings start at L1 index 2 (VA >= 0x80000000). */
#define UACCESS_VA_MIN USER_CODE_BASE

namespace {

int user_range_ok(uintptr_t uaddr, size_t len) {
  if (len == 0) {
    return 0;
  }
  if (uaddr < UACCESS_VA_MIN) {
    return -1;
  }
  /* Overflow / wrap. */
  if (uaddr + len < uaddr) {
    return -1;
  }
  return 0;
}

/*
 * Resolve a user VA to a page PTE. Rejects L1/L2 blocks so identity maps
 * cannot be used as "user" memory.
 */
int lookup_user_pte(AddrSpace* as, uintptr_t va, uint64_t* pte_out) {
  if (as == nullptr || as->l1 == nullptr || pte_out == nullptr) {
    return -1;
  }
  if (va < UACCESS_VA_MIN) {
    return -1;
  }

  unsigned l1_index = static_cast<unsigned>((va >> 30) & 0x1ffu);
  uint64_t l1e = as->l1[l1_index];
  if ((l1e & (PTE_VALID | PTE_TABLE)) != (PTE_VALID | PTE_TABLE)) {
    return -1;
  }

  uint64_t* l2 = reinterpret_cast<uint64_t*>(phys_to_virt(l1e & PTE_ADDR_MASK));
  unsigned l2_index = static_cast<unsigned>((va >> 21) & 0x1ffu);
  uint64_t l2e = l2[l2_index];
  if ((l2e & (PTE_VALID | PTE_TABLE)) != (PTE_VALID | PTE_TABLE)) {
    return -1;
  }

  uint64_t* l3 = reinterpret_cast<uint64_t*>(phys_to_virt(l2e & PTE_ADDR_MASK));
  unsigned l3_index = static_cast<unsigned>((va >> 12) & 0x1ffu);
  uint64_t l3e = l3[l3_index];
  if ((l3e & (PTE_VALID | PTE_TABLE)) != PTE_PAGE) {
    return -1;
  }

  *pte_out = l3e;
  return 0;
}

int pte_readable(uint64_t pte) {
  uint64_t ap = pte & PTE_AP_MASK;
  return ap == PTE_AP_EL0_RW || ap == PTE_AP_EL0_RO;
}

int pte_writable(uint64_t pte) {
  return (pte & PTE_AP_MASK) == PTE_AP_EL0_RW;
}

/*
 * Copy one contiguous run that stays within a single page, via the current
 * TTBR0 user mapping (validated first).
 */
int copy_user_page(uintptr_t uaddr, size_t len, int to_user, void* kdst,
                   const void* ksrc) {
  AddrSpace* as = Process::current != nullptr ? &Process::current->as : nullptr;
  uint64_t pte = 0;
  if (lookup_user_pte(as, uaddr, &pte) != 0) {
    return -1;
  }
  if (to_user) {
    if (!pte_writable(pte) || ksrc == nullptr) {
      return -1;
    }
  } else if (!pte_readable(pte) || kdst == nullptr) {
    return -1;
  }

  /* User TTBR0 is active during EL0 svc; VA is live after the check. */
  if (to_user) {
    memcpy(reinterpret_cast<void*>(uaddr), ksrc, len);
  } else {
    memcpy(kdst, reinterpret_cast<const void*>(uaddr), len);
  }
  return 0;
}

int copy_user(uintptr_t uaddr, size_t len, int to_user, void* kdst,
              const void* ksrc) {
  if (len != 0 && ((to_user && ksrc == nullptr) ||
                   (!to_user && kdst == nullptr))) {
    return -1;
  }
  if (user_range_ok(uaddr, len) != 0) {
    return -1;
  }
  if (Process::current == nullptr || Process::current->as.l1 == nullptr) {
    return -1;
  }

  uint8_t* kd = static_cast<uint8_t*>(kdst);
  const uint8_t* ks = static_cast<const uint8_t*>(ksrc);
  while (len > 0) {
    size_t page_off = static_cast<size_t>(uaddr & (PAGE_SIZE - 1u));
    size_t chunk = PAGE_SIZE - page_off;
    if (chunk > len) {
      chunk = len;
    }
    if (copy_user_page(uaddr, chunk, to_user, kd, ks) != 0) {
      return -1;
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
  return 0;
}

}  // namespace

int UAccess::copyin(void* dst, uintptr_t user_src, size_t len) {
  return copy_user(user_src, len, 0, dst, nullptr);
}

int UAccess::copyout(uintptr_t user_dst, const void* src, size_t len) {
  return copy_user(user_dst, len, 1, nullptr, src);
}

int UAccess::copyinstr(char* dst, uintptr_t user_src, size_t max) {
  if (dst == nullptr || max == 0) {
    return -1;
  }
  for (size_t i = 0; i < max; i++) {
    char c = 0;
    if (copyin(&c, user_src + i, 1) != 0) {
      return -1;
    }
    dst[i] = c;
    if (c == '\0') {
      return 0;
    }
  }
  dst[max - 1] = '\0';
  return -1; /* not NUL-terminated within max */
}
