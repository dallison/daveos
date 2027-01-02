// AArch64 stage-1 translation tables for user address spaces: 4 KiB granule,
// a 4-level walk (L0 512 GiB, L1 1 GiB, L2 2 MiB, L3 4 KiB), 512 entries per
// table. Matches TCR T0SZ=16 (48-bit user VA). Portable code reaches this
// only through kernel/mm/pgtable.h.

#include "pgtable.h"

#include "board.h"
#include "mmu.h"
#include "pan.h"
#include "pmm.h"
#include "thread.h"
#include "vmm.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

extern "C" {
extern uint64_t mmu_empty_user_l1[];
}

namespace Pgtable {
namespace {

/* Descriptor bits (ARM ARM D8.3). Bits 55..58 are IGNORED by hardware and
 * carry the portable Leaf markers. */
constexpr uint64_t kValid = UINT64_C(1) << 0;
constexpr uint64_t kTable = UINT64_C(1) << 1;
constexpr uint64_t kTableOrPage = kValid | kTable;
constexpr uint64_t kAttrNormal = UINT64_C(1) << 2;
constexpr uint64_t kAttrMask = UINT64_C(7) << 2;
constexpr uint64_t kApEl0Rw = UINT64_C(1) << 6; /* AP=01: EL0 read/write */
constexpr uint64_t kApEl0Ro = UINT64_C(3) << 6; /* AP=11: EL0 read-only */
constexpr uint64_t kApMask = UINT64_C(3) << 6;
constexpr uint64_t kPxn = UINT64_C(1) << 53;
constexpr uint64_t kUxn = UINT64_C(1) << 54;
constexpr uint64_t kAf = UINT64_C(1) << 10;
constexpr uint64_t kNg = UINT64_C(1) << 11; /* non-global: tagged with TTBR0 ASID */
constexpr uint64_t kIsh = UINT64_C(3) << 8;
constexpr uint64_t kSoftCow = UINT64_C(1) << 55;
constexpr uint64_t kSoftWantRw = UINT64_C(1) << 56;
constexpr uint64_t kSoftShared = UINT64_C(1) << 57;
constexpr uint64_t kSoftLocked = UINT64_C(1) << 58;
constexpr uint64_t kSoftMask =
    kSoftCow | kSoftWantRw | kSoftShared | kSoftLocked;
constexpr uint64_t kAddrMask = UINT64_C(0x000ffffffffff000);

constexpr unsigned kEntries = 512;
constexpr uintptr_t kL0Span = UINT64_C(1) << 39;
constexpr uintptr_t kL1Span = UINT64_C(1) << 30;
constexpr uintptr_t kL2Span = UINT64_C(1) << 21;
constexpr uintptr_t kPageSpan = UINT64_C(1) << 12;

unsigned l0_index(uintptr_t va) {
  return static_cast<unsigned>((va >> 39) & 0x1ffu);
}
unsigned l1_index(uintptr_t va) {
  return static_cast<unsigned>((va >> 30) & 0x1ffu);
}
unsigned l2_index(uintptr_t va) {
  return static_cast<unsigned>((va >> 21) & 0x1ffu);
}
unsigned l3_index(uintptr_t va) {
  return static_cast<unsigned>((va >> 12) & 0x1ffu);
}

/* Table descriptor (L0/L1/L2): valid and TABLE bit set. */
bool is_table(uint64_t e) { return (e & kTableOrPage) == kTableOrPage; }

/* Page descriptor (L3). Same bit pattern as a table at this level. */
bool is_page(uint64_t e) { return (e & kTableOrPage) == kTableOrPage; }

uint64_t* table_virt(uint64_t desc) {
  return reinterpret_cast<uint64_t*>(phys_to_virt(desc & kAddrMask));
}

uint64_t table_desc(const uint64_t* table) {
  return virt_to_phys(reinterpret_cast<uintptr_t>(table)) | kValid | kTable;
}

uint64_t* alloc_table() {
  auto page = pmm.alloc();
  if (!page) {
    return nullptr;
  }
  return static_cast<uint64_t*>(*page);
}

/* L3 table covering |va|, or null if any level above is absent. */
uint64_t* walk_l3(const uint64_t* root, uintptr_t va) {
  if (root == nullptr) {
    return nullptr;
  }
  uint64_t e0 = root[l0_index(va)];
  if (!is_table(e0)) {
    return nullptr;
  }
  const uint64_t* l1 = table_virt(e0);
  uint64_t e1 = l1[l1_index(va)];
  if (!is_table(e1)) {
    return nullptr;
  }
  const uint64_t* l2 = table_virt(e1);
  uint64_t e2 = l2[l2_index(va)];
  if (!is_table(e2)) {
    return nullptr;
  }
  return table_virt(e2);
}

/* Ensure a child table exists at |slot|; return it or null on OOM/block. */
uint64_t* ensure_table(uint64_t* parent, unsigned index) {
  uint64_t e = parent[index];
  if (is_table(e)) {
    return table_virt(e);
  }
  if (e & kValid) {
    return nullptr; /* block descriptor: not used by this kernel */
  }
  uint64_t* child = alloc_table();
  if (child == nullptr) {
    return nullptr;
  }
  parent[index] = table_desc(child);
  return child;
}

/* L3 table covering |va|, creating missing intermediate tables. */
uint64_t* walk_create(uint64_t* root, uintptr_t va) {
  uint64_t* l1 = ensure_table(root, l0_index(va));
  if (l1 == nullptr) {
    return nullptr;
  }
  uint64_t* l2 = ensure_table(l1, l1_index(va));
  if (l2 == nullptr) {
    return nullptr;
  }
  return ensure_table(l2, l2_index(va));
}

/* Drop a reference on every leaf frame, then free the L3 table. */
void free_l3(uint64_t* l3) {
  for (unsigned i = 0; i < kEntries; i++) {
    uint64_t e = l3[i];
    if (is_page(e) && (e & kAttrMask) != 0) {
      pmm.unref(reinterpret_cast<void*>(phys_to_virt(e & kAddrMask)));
    }
  }
  pmm.free(l3);
}

void free_l2(uint64_t* l2) {
  for (unsigned i = 0; i < kEntries; i++) {
    uint64_t e = l2[i];
    if (is_table(e)) {
      free_l3(table_virt(e));
    }
  }
  pmm.free(l2);
}

void free_l1(uint64_t* l1) {
  for (unsigned i = 0; i < kEntries; i++) {
    uint64_t e = l1[i];
    if (is_table(e)) {
      free_l2(table_virt(e));
    }
  }
  pmm.free(l1);
}

/* Access that EL0 has, from the descriptor's AP and UXN bits. */
unsigned intent_of(uint64_t pte) {
  const bool exec = (pte & kUxn) == 0;
  if ((pte & kSoftWantRw) != 0) {
    return exec ? VMM_PAGE_RWX_EL0 : VMM_PAGE_RW_EL0;
  }
  if (exec) {
    if ((pte & kApMask) == kApEl0Rw) {
      return VMM_PAGE_RWX_EL0;
    }
    return VMM_PAGE_RX_EL0;
  }
  /* AP=00 is only PROT_NONE; fork must not give the child read access. */
  if ((pte & kApMask) == 0) {
    return VMM_PAGE_NONE_EL0;
  }
  if ((pte & kApMask) == kApEl0Rw) {
    return VMM_PAGE_RW_EL0;
  }
  return VMM_PAGE_R_EL0;
}

Leaf decode(uint64_t pte) {
  Leaf l;
  l.pa = pte & kAddrMask;
  l.prot = intent_of(pte);
  l.cow = (pte & kSoftCow) != 0;
  l.want_rw = (pte & kSoftWantRw) != 0;
  l.shared = (pte & kSoftShared) != 0;
  l.locked = (pte & kSoftLocked) != 0;
  l.device = (pte & kAttrMask) == 0;
  const uint64_t ap = pte & kApMask;
  l.el0_read = ap == kApEl0Rw || ap == kApEl0Ro;
  l.el0_write = ap == kApEl0Rw;
  return l;
}

/* Build a page descriptor for |l|. A COW leaf is installed read-only until
 * a write fault breaks the share. False if |l.prot| is unknown. */
bool encode(const Leaf& l, uint64_t* out) {
  if (l.device && (l.prot == VMM_PAGE_RX_EL0 || l.prot == VMM_PAGE_RWX_EL0 ||
                   l.cow || l.want_rw)) {
    return false;
  }
  /* Non-global so software PAN can drop the entry by switching ASID. */
  uint64_t pte = (l.pa & kAddrMask) | kValid | kTable | kAf | kNg;
  if (!l.device) {
    pte |= kIsh | kAttrNormal;
  }
  if (l.prot == VMM_PAGE_RX_EL0) {
    pte |= kApEl0Ro | kPxn;
  } else if (l.prot == VMM_PAGE_RWX_EL0) {
    /* EL0 may execute; the kernel still may not (PXN). */
    pte |= (l.cow ? kApEl0Ro : kApEl0Rw) | kPxn;
  } else if (l.prot == VMM_PAGE_RW_EL0) {
    pte |= (l.cow ? kApEl0Ro : kApEl0Rw) | kUxn | kPxn;
  } else if (l.prot == VMM_PAGE_R_EL0) {
    pte |= kApEl0Ro | kUxn | kPxn;
  } else if (l.prot == VMM_PAGE_NONE_EL0) {
    pte |= kUxn | kPxn; /* AP=00: no EL0 access */
  } else {
    return false;
  }
  if (l.cow) {
    pte |= kSoftCow;
  }
  if (l.want_rw) {
    pte |= kSoftWantRw;
  }
  if (l.shared) {
    pte |= kSoftShared;
  }
  if (l.locked) {
    pte |= kSoftLocked;
  }
  *out = pte;
  return true;
}

}  // namespace

KStatus create(uint64_t** root) {
  uint64_t* table = alloc_table();
  if (table == nullptr) {
    return kerr(KError::Nomem);
  }
  *root = table;
  return kok();
}

void destroy(uint64_t* root) {
  if (root == nullptr) {
    return;
  }
  for (unsigned i = 0; i < kEntries; i++) {
    uint64_t e = root[i];
    if (is_table(e)) {
      free_l1(table_virt(e));
    }
  }
  pmm.free(root);
}

size_t table_count(const uint64_t* root) {
  if (root == nullptr) {
    return 0;
  }
  size_t n = 1; /* root L0 */
  for (unsigned i = 0; i < kEntries; i++) {
    uint64_t e0 = root[i];
    if (!is_table(e0)) {
      continue;
    }
    const uint64_t* l1 = table_virt(e0);
    n++;
    for (unsigned j = 0; j < kEntries; j++) {
      uint64_t e1 = l1[j];
      if (!is_table(e1)) {
        continue;
      }
      const uint64_t* l2 = table_virt(e1);
      n++;
      for (unsigned k = 0; k < kEntries; k++) {
        if (is_table(l2[k])) {
          n++;
        }
      }
    }
  }
  return n;
}

bool lookup(const uint64_t* root, uintptr_t va, Leaf* out) {
  uint64_t* l3 = walk_l3(root, va);
  if (l3 == nullptr) {
    return false;
  }
  uint64_t e = l3[l3_index(va)];
  if (!is_page(e)) {
    return false;
  }
  if (out != nullptr) {
    *out = decode(e);
  }
  return true;
}

bool next(const uint64_t* root, uintptr_t* va, uintptr_t end, Leaf* out) {
  if (root == nullptr) {
    return false;
  }
  uintptr_t a = *va;
  while (a < end) {
    uint64_t e0 = root[l0_index(a)];
    if (!is_table(e0)) {
      a = (a | (kL0Span - 1)) + 1;
      continue;
    }
    const uint64_t* l1 = table_virt(e0);
    uint64_t e1 = l1[l1_index(a)];
    if (!is_table(e1)) {
      a = (a | (kL1Span - 1)) + 1;
      continue;
    }
    const uint64_t* l2 = table_virt(e1);
    uint64_t e2 = l2[l2_index(a)];
    if (!is_table(e2)) {
      a = (a | (kL2Span - 1)) + 1;
      continue;
    }
    const uint64_t* l3 = table_virt(e2);
    uint64_t e3 = l3[l3_index(a)];
    if (is_page(e3)) {
      *va = a;
      *out = decode(e3);
      return true;
    }
    a += kPageSpan;
  }
  return false;
}

KStatus install(uint64_t* root, uintptr_t va, const Leaf& leaf) {
  uint64_t* l3 = walk_create(root, va);
  if (l3 == nullptr) {
    return kerr(KError::Nomem);
  }
  uint64_t pte = 0;
  if (!encode(leaf, &pte)) {
    return kerr(KError::Inval);
  }
  l3[l3_index(va)] = pte;
  return kok();
}

void clear(uint64_t* root, uintptr_t va) {
  uint64_t* l3 = walk_l3(root, va);
  if (l3 != nullptr) {
    l3[l3_index(va)] = 0;
  }
}

void activate(const uint64_t* root) {
  uint64_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(root));
  if (g_pan_mode == 2u) {
    uint32_t cpu = this_cpu()->index;
    if (cpu < kMaxCpus) {
      g_pan_ttbr0[cpu] = pa | kPanUserAsid;
    }
    /* Stay on the empty ASID-0 root. The flush drops the previous
     * process's non-global ASID-1 entries. */
    mmu.switch_user_ttbr(g_pan_empty_ttbr0);
    return;
  }
  mmu.switch_user_ttbr(pa);
}

void activate_empty() {
  if (g_pan_mode == 2u) {
    uint32_t cpu = this_cpu()->index;
    if (cpu < kMaxCpus) {
      g_pan_ttbr0[cpu] = g_pan_empty_ttbr0;
    }
    mmu_set_ttbr0(g_pan_empty_ttbr0);
    return;
  }
  mmu.switch_user_ttbr(
      virt_to_phys(reinterpret_cast<uintptr_t>(mmu_empty_user_l1)));
}

}  // namespace Pgtable
