#include "pmm.h"

#include "board.h"
#include "irqsave.h"
#include "physmem.h"

#include <stdint.h>
#include <string.h>

extern "C" {
extern char _end[];
}

void Pmm::init() {
  ram_base_phys_ = PhysMem::base_phys();
  ram_end_phys_ = PhysMem::end_phys();
  span_pages_ = (ram_end_phys_ - ram_base_phys_) / PAGE_SIZE;
  PhysMem::Region bank0 = PhysMem::region(0);

  /* `_end` is past .bss, including `__davecc_guest_heap_storage`. */
  uintptr_t free_start =
      align_up(virt_to_phys(reinterpret_cast<uintptr_t>(_end)), PAGE_SIZE);

  /* Contiguous refcount and use tables carved from bank 0 before the free list.
   * Initialize every slot to Hole; real RAM banks are marked Kernel or Free
   * below so disjoint-bank gaps (GPU RAM, MMIO) can never be allocated. */
  size_t ref_bytes = span_pages_ * sizeof(uint16_t);
  size_t ref_pages = (ref_bytes + PAGE_SIZE - 1u) / PAGE_SIZE;
  size_t use_pages = (span_pages_ + PAGE_SIZE - 1u) / PAGE_SIZE;
  contract_assert(free_start + (ref_pages + use_pages) * PAGE_SIZE +
                      PAGE_SIZE <=
                  bank0.end);
  refs_ = reinterpret_cast<uint16_t*>(phys_to_virt(free_start));
  memset(refs_, 0, ref_pages * PAGE_SIZE);
  free_start += ref_pages * PAGE_SIZE;
  uses_ = reinterpret_cast<uint8_t*>(phys_to_virt(free_start));
  memset(uses_, static_cast<int>(PageUse::Hole), use_pages * PAGE_SIZE);
  free_start += use_pages * PAGE_SIZE;

  /* Frames below free_start in bank 0 are not allocatable: kernel image,
   * heap arena, and the refs/uses tables. */
  total_pages_ = 0;
  for (uintptr_t pa = bank0.base; pa < free_start && pa < bank0.end;
       pa += PAGE_SIZE) {
    uses_[frame_index(pa)] = static_cast<uint8_t>(PageUse::Kernel);
    total_pages_++;
  }

  /* Push higher banks first so bank 0 (< 1 GiB) sits near the head of
   * free_list_ during early boot (DMA-friendly for ext4/sdhci). Keep the
   * live boot DTB reserved if it sits in usable RAM above free_start. */
  PhysMem::Region dtb = PhysMem::dtb_phys_range();
  free_list_ = nullptr;
  free_pages_ = 0;
  for (size_t ri = PhysMem::region_count(); ri > 0; --ri) {
    PhysMem::Region r = PhysMem::region(ri - 1);
    uintptr_t start = (ri == 1 && free_start > r.base) ? free_start : r.base;
    for (uintptr_t pa = start; pa + PAGE_SIZE <= r.end; pa += PAGE_SIZE) {
      total_pages_++;
      if (dtb.end > dtb.base && pa >= dtb.base && pa < dtb.end) {
        uses_[frame_index(pa)] = static_cast<uint8_t>(PageUse::Kernel);
        continue;
      }
      free_unlocked(reinterpret_cast<void*>(phys_to_virt(pa)));
    }
  }

  /* Shared zero page: base ref=1 pins it for the lifetime of the kernel.
   * ref/unref are no-ops on it so large COW anon maps cannot overflow the
   * uint16_t refcount (a 256 MiB+ zero-backed map would otherwise assert). */
  auto zp = alloc();
  contract_assert(zp.has_value());
  zero_page_ = *zp;
}

uintptr_t Pmm::zero_page_phys() const {
  return virt_to_phys(reinterpret_cast<uintptr_t>(zero_page_));
}

void Pmm::free_unlocked(void* page) {
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(page));
  uses_[frame_index(pa)] = static_cast<uint8_t>(PageUse::Free);
  auto* node = static_cast<FreePage*>(page);
  node->prev = nullptr;
  node->next = free_list_;
  if (free_list_ != nullptr) {
    free_list_->prev = node;
  }
  free_list_ = node;
  free_pages_++;
}

void Pmm::claim_unlocked(FreePage* page, PageUse use) {
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(page));
  contract_assert(in_ram(pa));
  size_t idx = frame_index(pa);
  contract_assert(refs_[idx] == 0 &&
                  uses_[idx] == static_cast<uint8_t>(PageUse::Free));
  if (page->prev != nullptr) {
    page->prev->next = page->next;
  } else {
    free_list_ = page->next;
  }
  if (page->next != nullptr) {
    page->next->prev = page->prev;
  }
  --free_pages_;
  refs_[idx] = 1;
  uses_[idx] = static_cast<uint8_t>(use);
}

KResult<void*> Pmm::alloc(PageUse use, bool zero) {
  IrqSave lock;
  FreePage* page = free_list_;
  if (page == nullptr) {
    return kerr_t<void*>(KError::Nomem);
  }
  claim_unlocked(page, use);
  if (zero) {
    memset(page, 0, PAGE_SIZE);
  }
  return page;
}

KResult<void*> Pmm::alloc_below(uintptr_t limit_pa, PageUse use, bool zero) {
  IrqSave lock;
  if (limit_pa <= ram_base_phys_ || free_pages_ == 0) {
    return kerr_t<void*>(KError::Nomem);
  }
  size_t max_idx = (limit_pa - ram_base_phys_) / PAGE_SIZE;
  if (max_idx > span_pages_) {
    max_idx = span_pages_;
  }
  constexpr uint8_t free = static_cast<uint8_t>(PageUse::Free);
  for (size_t i = 0; i < max_idx; ++i) {
    if (uses_[i] == free) {
      auto* page = reinterpret_cast<FreePage*>(
          phys_to_virt(ram_base_phys_ + i * PAGE_SIZE));
      claim_unlocked(page, use);
      if (zero) {
        memset(page, 0, PAGE_SIZE);
      }
      return page;
    }
  }
  return kerr_t<void*>(KError::Nomem);
}

size_t Pmm::find_run_locked(size_t n_pages, size_t max_idx) const {
  constexpr uint8_t free = static_cast<uint8_t>(PageUse::Free);
  if (max_idx > span_pages_) {
    max_idx = span_pages_;
  }
  if (n_pages <= 16 && max_idx == span_pages_) {
    /* Page faults usually hit on the first candidate. Probe physical
     * neighbors in the byte table, independent of free-list order. */
    size_t probes = 0;
    for (auto* p = free_list_; p != nullptr && probes < 256;
         p = p->next, ++probes) {
      size_t lo = frame_index(virt_to_phys(reinterpret_cast<uintptr_t>(p)));
      size_t hi = lo + 1;
      while (hi - lo < n_pages && lo > 0 && uses_[lo - 1] == free) {
        --lo;
      }
      while (hi - lo < n_pages && hi < max_idx && uses_[hi] == free) {
        ++hi;
      }
      if (hi - lo == n_pages) {
        return lo;
      }
    }
    return span_pages_;
  }
  /* Large or DMA-bounded allocations search uses_[0 .. max_idx). Holes are
   * marked PageUse::Hole != Free, so runs can never cross bank boundaries. */
  size_t run = 0;
  for (size_t i = 0; i < max_idx; ++i) {
    run = uses_[i] == free ? run + 1 : 0;
    if (run == n_pages) {
      return i + 1 - run;
    }
  }
  return span_pages_;
}

KResult<void*> Pmm::alloc_contiguous(size_t n_pages, PageUse use, bool zero) {
  if (n_pages == 0) {
    return kerr_t<void*>(KError::Inval);
  }
  if (n_pages == 1) {
    return alloc(use, zero);
  }

  IrqSave lock;
  if (free_pages_ < n_pages) {
    return kerr_t<void*>(KError::Nomem);
  }
  size_t start = find_run_locked(n_pages, span_pages_);
  if (start == span_pages_) {
    return kerr_t<void*>(KError::Nomem);
  }
  uintptr_t base = phys_to_virt(ram_base_phys_ + start * PAGE_SIZE);
  for (size_t i = 0; i < n_pages; ++i) {
    claim_unlocked(reinterpret_cast<FreePage*>(base + i * PAGE_SIZE), use);
  }
  if (zero) {
    memset(reinterpret_cast<void*>(base), 0, n_pages * PAGE_SIZE);
  }
  return reinterpret_cast<void*>(base);
}

KResult<void*> Pmm::alloc_contiguous_below(size_t n_pages, uintptr_t limit_pa,
                                           PageUse use, bool zero) {
  if (n_pages == 0) {
    return kerr_t<void*>(KError::Inval);
  }
  if (n_pages == 1) {
    return alloc_below(limit_pa, use, zero);
  }

  IrqSave lock;
  if (limit_pa <= ram_base_phys_ || free_pages_ < n_pages) {
    return kerr_t<void*>(KError::Nomem);
  }
  size_t max_idx = (limit_pa - ram_base_phys_) / PAGE_SIZE;
  if (max_idx > span_pages_) {
    max_idx = span_pages_;
  }
  size_t start = find_run_locked(n_pages, max_idx);
  if (start == span_pages_) {
    return kerr_t<void*>(KError::Nomem);
  }
  uintptr_t base = phys_to_virt(ram_base_phys_ + start * PAGE_SIZE);
  for (size_t i = 0; i < n_pages; ++i) {
    claim_unlocked(reinterpret_cast<FreePage*>(base + i * PAGE_SIZE), use);
  }
  if (zero) {
    memset(reinterpret_cast<void*>(base), 0, n_pages * PAGE_SIZE);
  }
  return reinterpret_cast<void*>(base);
}

void Pmm::release_secret(void* page, size_t idx) {
  if (uses_[idx] != static_cast<uint8_t>(PageUse::Secret) ||
      secret_release_ == nullptr) {
    return;
  }
  /* The hook restores the direct map. free_unlocked then stores the free-list
   * link through that kernel pointer. */
  uses_[idx] = static_cast<uint8_t>(PageUse::Kernel);
  secret_release_(page);
}

void Pmm::free(void* page) {
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(page));
  contract_assert(in_ram(pa));
  IrqSave lock;
  size_t idx = frame_index(pa);
  contract_assert(refs_[idx] == 1);
  refs_[idx] = 0;
  release_secret(page, idx);
  free_unlocked(page);
}

void Pmm::ref(void* page) {
  if (page == zero_page_) {
    return; /* immortal shared zero page */
  }
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(page));
  contract_assert(in_ram(pa));
  IrqSave lock;
  size_t idx = frame_index(pa);
  contract_assert(refs_[idx] > 0);
  contract_assert(refs_[idx] < 0xffffu);
  refs_[idx]++;
}

void Pmm::unref(void* page) {
  if (page == zero_page_) {
    return; /* immortal shared zero page */
  }
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(page));
  contract_assert(in_ram(pa));
  IrqSave lock;
  size_t idx = frame_index(pa);
  contract_assert(refs_[idx] > 0);
  refs_[idx]--;
  if (refs_[idx] == 0) {
    release_secret(page, idx);
    free_unlocked(page);
  }
}

bool Pmm::is_secret(uintptr_t pa) const {
  pa &= ~(PAGE_SIZE - 1u);
  if (!in_ram(pa)) {
    return false;
  }
  return uses_[frame_index(pa)] == static_cast<uint8_t>(PageUse::Secret);
}

uint16_t Pmm::refcount(void* page) const {
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(page));
  contract_assert(in_ram(pa));
  IrqSave lock;
  return refs_[frame_index(pa)];
}

void Pmm::set_use(void* page, PageUse use) {
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(page));
  contract_assert(in_ram(pa));
  IrqSave lock;
  size_t idx = frame_index(pa);
  contract_assert(refs_[idx] > 0);
  uses_[idx] = static_cast<uint8_t>(use);
}

PageUse Pmm::use_at(size_t idx) const {
  contract_assert(idx < span_pages_);
  return static_cast<PageUse>(uses_[idx]);
}

uint16_t Pmm::refs_at(size_t idx) const {
  contract_assert(idx < span_pages_);
  return refs_[idx];
}

Pmm pmm;
