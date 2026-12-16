#include "directmap.h"

#include "board.h"
#include "cpu.h"
#include "pmm.h"

#include <stdint.h>

/*
 * TTBR1 L1 is one entry per 1 GiB (T1SZ=25). Replacing a live block with a
 * table that maps the same addresses, then invalidating TLB, keeps the kernel
 * executing out of that block. Only the secret frame's 4 KiB leaf is cleared.
 */

extern uint64_t mmu_l1_table[];

namespace {

constexpr uint64_t kPteTypeMask = 0x3;
constexpr uint64_t kPteBlock = 0x1;
constexpr uint64_t kPteTable = 0x3;
constexpr uint64_t kPtePage = 0x3;
constexpr uint64_t kAttrIndexShift = 2;
constexpr uint64_t kAttrNormal = 1;
constexpr int kL1Bits = 30;
constexpr int kL2Bits = 21;
constexpr uint64_t kGiB = uint64_t{1} << kL1Bits;
constexpr uint64_t kTwoMiB = uint64_t{1} << kL2Bits;
constexpr uint64_t kEntries = 512;

/* Bits [47:12] hold an output address. */
constexpr uint64_t kOa47_12 = (uint64_t{0xfffffffff} << 12);

uint32_t map_lock = 0;

class MapLock {
 public:
  MapLock() {
    while (__atomic_exchange_n(&map_lock, 1u, __ATOMIC_ACQUIRE) != 0) {
      cpu_relax();
    }
  }
  ~MapLock() { __atomic_store_n(&map_lock, 0u, __ATOMIC_RELEASE); }
  MapLock(const MapLock&) = delete;
  MapLock& operator=(const MapLock&) = delete;
};

uint64_t attrs_of(uint64_t entry) { return entry & ~(kOa47_12 | kPteTypeMask); }

bool normal_block(uint64_t entry) {
  return (entry & kPteTypeMask) == kPteBlock &&
         ((entry >> kAttrIndexShift) & 0x7) == kAttrNormal;
}

uint64_t* table_va(uint64_t entry) {
  uintptr_t pa = static_cast<uintptr_t>(entry & kOa47_12);
  return reinterpret_cast<uint64_t*>(phys_to_virt(pa));
}

void publish_table(volatile uint64_t* slot, void* table) {
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(table), PAGE_SIZE);
  *slot = virt_to_phys(reinterpret_cast<uintptr_t>(table)) | kPteTable;
  cpu_dcache_clean_va(reinterpret_cast<uintptr_t>(slot));
  cpu_tlb_invalidate_all();
}

/* Turn L1[idx] from a 1 GiB block into 512 2 MiB blocks. */
bool split_l1(uint64_t idx) {
  if (idx >= kEntries) {
    return false;
  }
  if ((mmu_l1_table[idx] & kPteTypeMask) == kPteTable) {
    return true;
  }
  auto table = pmm.alloc(PageUse::Kernel, true);
  if (!table) {
    return false;
  }
  MapLock guard;
  if ((mmu_l1_table[idx] & kPteTypeMask) == kPteTable) {
    pmm.free(*table);
    return true;
  }
  uint64_t block = mmu_l1_table[idx];
  if (!normal_block(block)) {
    pmm.free(*table);
    return false;
  }
  uint64_t attrs = attrs_of(block);
  uint64_t base = idx * kGiB;
  auto* l2 = static_cast<uint64_t*>(*table);
  for (uint64_t i = 0; i < kEntries; i++) {
    l2[i] = (base + i * kTwoMiB) | attrs | kPteBlock;
  }
  publish_table(&mmu_l1_table[idx], *table);
  return true;
}

/* Turn the 2 MiB block covering |pa| into 512 4 KiB pages. */
bool split_l2(uintptr_t pa) {
  uint64_t l1 = mmu_l1_table[pa >> kL1Bits];
  if ((l1 & kPteTypeMask) != kPteTable) {
    return false;
  }
  uint64_t* l2 = table_va(l1);
  uint64_t l2_i = (pa >> kL2Bits) & (kEntries - 1);
  if ((l2[l2_i] & kPteTypeMask) == kPteTable) {
    return true;
  }
  auto table = pmm.alloc(PageUse::Kernel, true);
  if (!table) {
    return false;
  }
  MapLock guard;
  l1 = mmu_l1_table[pa >> kL1Bits];
  if ((l1 & kPteTypeMask) != kPteTable) {
    pmm.free(*table);
    return false;
  }
  l2 = table_va(l1);
  if ((l2[l2_i] & kPteTypeMask) == kPteTable) {
    pmm.free(*table);
    return true;
  }
  uint64_t block = l2[l2_i];
  if (!normal_block(block)) {
    pmm.free(*table);
    return false;
  }
  uint64_t attrs = attrs_of(block);
  constexpr uint64_t kOa2m = ((uint64_t{1} << 48) - 1) & ~(kTwoMiB - 1);
  uint64_t base = block & kOa2m;
  auto* l3 = static_cast<uint64_t*>(*table);
  for (uint64_t i = 0; i < kEntries; i++) {
    l3[i] = (base + i * PAGE_SIZE) | attrs | kPtePage;
  }
  publish_table(&l2[l2_i], *table);
  return true;
}

uint64_t* l3_slot(uintptr_t pa) {
  uint64_t l1 = mmu_l1_table[pa >> kL1Bits];
  if ((l1 & kPteTypeMask) != kPteTable) {
    return nullptr;
  }
  uint64_t* l2 = table_va(l1);
  uint64_t l2e = l2[(pa >> kL2Bits) & (kEntries - 1)];
  if ((l2e & kPteTypeMask) != kPteTable) {
    return nullptr;
  }
  uint64_t* l3 = table_va(l2e);
  return &l3[(pa >> 12) & (kEntries - 1)];
}

}  // namespace

void directmap_show(void* page) {
  if (page == nullptr) {
    return;
  }
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(page));
  MapLock guard;
  uint64_t* slot = l3_slot(pa);
  if (slot == nullptr) {
    return; /* still a block: the frame is already visible */
  }
  if ((*slot & 1ull) != 0) {
    return;
  }
  uint64_t sample = 0;
  uint64_t* l3 = slot - ((pa >> 12) & (kEntries - 1));
  for (uint64_t i = 0; i < kEntries; i++) {
    if ((l3[i] & 1ull) != 0) {
      sample = l3[i];
      break;
    }
  }
  uint64_t attrs = sample != 0 ? attrs_of(sample)
                               : (attrs_of(0) | (1ull << 10) | (3ull << 8) |
                                  (1ull << 2) | (1ull << 54));
  *slot = (pa & ~uintptr_t{PAGE_SIZE - 1}) | attrs | kPtePage;
  cpu_dcache_clean_va(reinterpret_cast<uintptr_t>(slot));
  cpu_tlb_invalidate_va(KERNEL_VA_BASE + pa);
}

void directmap_init() { pmm.set_secret_release(directmap_show); }

bool directmap_hide(void* page) {
  if (page == nullptr) {
    return false;
  }
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(page));
  if ((pa & (PAGE_SIZE - 1u)) != 0) {
    return false;
  }
  if (!split_l1(pa >> kL1Bits) || !split_l2(pa)) {
    return false;
  }
  MapLock guard;
  uint64_t* slot = l3_slot(pa);
  if (slot == nullptr) {
    return false;
  }
  *slot = 0;
  cpu_dcache_clean_va(reinterpret_cast<uintptr_t>(slot));
  cpu_tlb_invalidate_va(KERNEL_VA_BASE + pa);
  return true;
}

bool directmap_is_hidden(uintptr_t pa) {
  pa &= ~(PAGE_SIZE - 1u);
  MapLock guard;
  uint64_t* slot = l3_slot(pa);
  if (slot == nullptr) {
    return false;
  }
  return (*slot & 1ull) == 0;
}
