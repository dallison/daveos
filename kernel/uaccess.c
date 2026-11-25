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
#define USER_VA_MIN USER_CODE_BASE

static int user_range_ok(uintptr_t uaddr, size_t len) {
  if (len == 0) {
    return 0;
  }
  if (uaddr < USER_VA_MIN) {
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
static int lookup_user_pte(AddrSpace *as, uintptr_t va, uint64_t *pte_out) {
  if (as == NULL || as->l1 == NULL || pte_out == NULL) {
    return -1;
  }
  if (va < USER_VA_MIN) {
    return -1;
  }

  unsigned l1_index = (unsigned)((va >> 30) & 0x1ffu);
  uint64_t l1e = as->l1[l1_index];
  if ((l1e & (PTE_VALID | PTE_TABLE)) != (PTE_VALID | PTE_TABLE)) {
    return -1;
  }

  uint64_t *l2 = (uint64_t *)phys_to_virt(l1e & PTE_ADDR_MASK);
  unsigned l2_index = (unsigned)((va >> 21) & 0x1ffu);
  uint64_t l2e = l2[l2_index];
  if ((l2e & (PTE_VALID | PTE_TABLE)) != (PTE_VALID | PTE_TABLE)) {
    return -1;
  }

  uint64_t *l3 = (uint64_t *)phys_to_virt(l2e & PTE_ADDR_MASK);
  unsigned l3_index = (unsigned)((va >> 12) & 0x1ffu);
  uint64_t l3e = l3[l3_index];
  if ((l3e & (PTE_VALID | PTE_TABLE)) != PTE_PAGE) {
    return -1;
  }

  *pte_out = l3e;
  return 0;
}

static int pte_readable(uint64_t pte) {
  uint64_t ap = pte & PTE_AP_MASK;
  return ap == PTE_AP_EL0_RW || ap == PTE_AP_EL0_RO;
}

static int pte_writable(uint64_t pte) {
  return (pte & PTE_AP_MASK) == PTE_AP_EL0_RW;
}

/*
 * Copy one contiguous run that stays within a single page, via the current
 * TTBR0 user mapping (validated first).
 */
static int copy_user_page(uintptr_t uaddr, size_t len, int to_user,
                          void *kdst, const void *ksrc) {
  AddrSpace *as = proc_current != NULL ? &proc_current->as : NULL;
  uint64_t pte = 0;
  if (lookup_user_pte(as, uaddr, &pte) != 0) {
    return -1;
  }
  if (to_user) {
    if (!pte_writable(pte) || ksrc == NULL) {
      return -1;
    }
  } else if (!pte_readable(pte) || kdst == NULL) {
    return -1;
  }

  /* User TTBR0 is active during EL0 svc; VA is live after the check. */
  if (to_user) {
    memcpy((void *)(uintptr_t)uaddr, ksrc, len);
  } else {
    memcpy(kdst, (const void *)(uintptr_t)uaddr, len);
  }
  return 0;
}

static int copy_user(uintptr_t uaddr, size_t len, int to_user, void *kdst,
                     const void *ksrc) {
  if (len != 0 && ((to_user && ksrc == NULL) || (!to_user && kdst == NULL))) {
    return -1;
  }
  if (user_range_ok(uaddr, len) != 0) {
    return -1;
  }
  if (proc_current == NULL || proc_current->as.l1 == NULL) {
    return -1;
  }

  uint8_t *kd = (uint8_t *)kdst;
  const uint8_t *ks = (const uint8_t *)ksrc;
  while (len > 0) {
    size_t page_off = (size_t)(uaddr & (PAGE_SIZE - 1u));
    size_t chunk = PAGE_SIZE - page_off;
    if (chunk > len) {
      chunk = len;
    }
    if (copy_user_page(uaddr, chunk, to_user, kd, ks) != 0) {
      return -1;
    }
    if (kd != NULL) {
      kd += chunk;
    }
    if (ks != NULL) {
      ks += chunk;
    }
    uaddr += chunk;
    len -= chunk;
  }
  return 0;
}

int copyin(void *dst, uintptr_t user_src, size_t len) {
  return copy_user(user_src, len, 0, dst, NULL);
}

int copyout(uintptr_t user_dst, const void *src, size_t len) {
  return copy_user(user_dst, len, 1, NULL, src);
}
