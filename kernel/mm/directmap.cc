#include "directmap.h"

#include "board.h"
#include "cpu.h"
#include "irqsave.h"
#include "pmm.h"

extern uint64_t mmu_l1_table[];

DirectMap::Guard::Guard(const DirectMap& map) : map_(map) { map_.lock_.lock(); }

DirectMap::Guard::~Guard() { map_.lock_.unlock(); }

uint64_t DirectMap::attrs_of(uint64_t entry) {
  return entry & ~(kOa47_12 | kPteTypeMask);
}

bool DirectMap::normal_block(uint64_t entry) {
  return (entry & kPteTypeMask) == kPteBlock &&
         ((entry >> kAttrIndexShift) & 0x7) == kAttrNormal;
}

uint64_t* DirectMap::table_va(uint64_t entry) {
  uintptr_t pa = static_cast<uintptr_t>(entry & kOa47_12);
  return reinterpret_cast<uint64_t*>(phys_to_virt(pa));
}

void DirectMap::publish_table(volatile uint64_t* slot, void* table) {
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(table), PAGE_SIZE);
  /* Replace a live block with a table that maps the same addresses. Clearing
   * the slot first would unmap the kernel's own fetch path. */
  *slot = virt_to_phys(reinterpret_cast<uintptr_t>(table)) | kPteTable;
  cpu_dcache_clean_va(reinterpret_cast<uintptr_t>(slot));
  cpu_tlb_invalidate_all();
}

bool DirectMap::split_l1(uint64_t idx) {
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
  Guard guard(*this);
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

bool DirectMap::split_l2(uintptr_t pa) {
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
  Guard guard(*this);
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

uint64_t* DirectMap::l3_slot(uintptr_t pa) const {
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

void DirectMap::collapse_visible(uintptr_t pa, void** free_l3, void** free_l2) {
  uint64_t l1e = mmu_l1_table[pa >> kL1Bits];
  if ((l1e & kPteTypeMask) != kPteTable) {
    return;
  }
  uint64_t* l2 = table_va(l1e);
  const uint64_t l2_i = (pa >> kL2Bits) & (kEntries - 1);
  uint64_t l2e = l2[l2_i];
  if ((l2e & kPteTypeMask) != kPteTable) {
    return;
  }
  uint64_t* l3 = table_va(l2e);
  const uintptr_t two_base = pa & ~(kTwoMiB - 1);
  uint64_t attrs = 0;
  for (uint64_t i = 0; i < kEntries; i++) {
    const uint64_t e = l3[i];
    if ((e & kPteTypeMask) != kPtePage) {
      return;
    }
    if ((e & kOa47_12) != (two_base + i * PAGE_SIZE)) {
      return;
    }
    if (i == 0) {
      attrs = attrs_of(e);
    } else if (attrs_of(e) != attrs) {
      return;
    }
  }
  l2[l2_i] = two_base | attrs | kPteBlock;
  cpu_dcache_clean_va(reinterpret_cast<uintptr_t>(&l2[l2_i]));
  cpu_tlb_invalidate_all();
  *free_l3 = l3;

  const uintptr_t gib_base = pa & ~(kGiB - 1);
  uint64_t l1_attrs = 0;
  for (uint64_t i = 0; i < kEntries; i++) {
    const uint64_t e = l2[i];
    if ((e & kPteTypeMask) != kPteBlock || !normal_block(e)) {
      return;
    }
    if ((e & kOa47_12) != (gib_base + i * kTwoMiB)) {
      return;
    }
    if (i == 0) {
      l1_attrs = attrs_of(e);
    } else if (attrs_of(e) != l1_attrs) {
      return;
    }
  }
  const uint64_t l1_i = pa >> kL1Bits;
  mmu_l1_table[l1_i] = gib_base | l1_attrs | kPteBlock;
  cpu_dcache_clean_va(reinterpret_cast<uintptr_t>(&mmu_l1_table[l1_i]));
  cpu_tlb_invalidate_all();
  *free_l2 = l2;
}

void DirectMap::show(void* page) {
  if (page == nullptr) {
    return;
  }
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(page));
  void* free_l3 = nullptr;
  void* free_l2 = nullptr;
  {
    Guard guard(*this);
    uint64_t* slot = l3_slot(pa);
    if (slot == nullptr) {
      return; /* still a block: the frame is already visible */
    }
    if ((*slot & 1ull) == 0) {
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
    collapse_visible(pa, &free_l3, &free_l2);
  }
  if (free_l3 != nullptr) {
    pmm.free(free_l3);
  }
  if (free_l2 != nullptr) {
    pmm.free(free_l2);
  }
}

void DirectMap::reveal(void* page) { show(page); }

void DirectMap::init() {
  pmm.set_secret_release([](void* page) { directmap.show(page); });
}

bool DirectMap::hide(void* page) {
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
  Guard guard(*this);
  uint64_t* slot = l3_slot(pa);
  if (slot == nullptr) {
    return false;
  }
  *slot = 0;
  cpu_dcache_clean_va(reinterpret_cast<uintptr_t>(slot));
  cpu_tlb_invalidate_va(KERNEL_VA_BASE + pa);
  return true;
}

bool DirectMap::is_hidden(uintptr_t pa) const {
  pa &= ~(PAGE_SIZE - 1u);
  Guard guard(*this);
  uint64_t* slot = l3_slot(pa);
  if (slot == nullptr) {
    return false;
  }
  return (*slot & 1ull) == 0;
}

bool DirectMap::split_to_page(uintptr_t pa) {
  pa &= ~(PAGE_SIZE - 1u);
  return split_l1(pa >> kL1Bits) && split_l2(pa);
}

uint64_t DirectMap::page_attrs(uintptr_t pa) const {
  pa &= ~(PAGE_SIZE - 1u);
  Guard guard(*this);
  uint64_t* slot = l3_slot(pa);
  if (slot == nullptr) {
    return 0;
  }
  return *slot;
}

bool DirectMap::set_page_attrs(uintptr_t pa, uint64_t attrs) {
  pa &= ~(PAGE_SIZE - 1u);
  if (!split_to_page(pa)) {
    return false;
  }
  Guard guard(*this);
  uint64_t* slot = l3_slot(pa);
  if (slot == nullptr) {
    return false;
  }
  *slot = pa | attrs | kPtePage;
  cpu_dcache_clean_va(reinterpret_cast<uintptr_t>(slot));
  cpu_tlb_invalidate_va(KERNEL_VA_BASE + pa);
  return true;
}

namespace {
constexpr size_t kPinSlots = 64;
struct PinSlot {
  uintptr_t pa = 0;
  uint32_t n = 0;
};
PinSlot g_pins[kPinSlots];
TicketLock g_pin_lock;
}  // namespace

bool DirectMap::pin(uintptr_t pa) {
  pa &= ~(PAGE_SIZE - 1u);
  g_pin_lock.lock();
  for (PinSlot& s : g_pins) {
    if (s.n != 0 && s.pa == pa) {
      s.n++;
      g_pin_lock.unlock();
      return true;
    }
  }
  PinSlot* free = nullptr;
  for (PinSlot& s : g_pins) {
    if (s.n == 0) {
      free = &s;
      break;
    }
  }
  if (free == nullptr) {
    g_pin_lock.unlock();
    return false;
  }
  bool ok = set_page_attrs(pa, kLeafAf | kLeafIsh | kLeafNormal | kLeafUxn |
                                   kLeafPxn);
  if (ok) {
    free->pa = pa;
    free->n = 1;
  }
  g_pin_lock.unlock();
  return ok;
}

void DirectMap::unpin(uintptr_t pa) {
  pa &= ~(PAGE_SIZE - 1u);
  g_pin_lock.lock();
  for (PinSlot& s : g_pins) {
    if (s.n != 0 && s.pa == pa) {
      s.n--;
      if (s.n == 0) {
        (void)hide(reinterpret_cast<void*>(phys_to_virt(pa)));
      }
      g_pin_lock.unlock();
      return;
    }
  }
  g_pin_lock.unlock();
}

DirectMap directmap;
