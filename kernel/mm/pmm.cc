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
  page_count_ = (ram_end_phys_ - ram_base_phys_) / PAGE_SIZE;

  /* `_end` is past .bss, including `__davecc_guest_heap_storage`. */
  uintptr_t free_start =
      align_up(virt_to_phys(reinterpret_cast<uintptr_t>(_end)), PAGE_SIZE);

  /* Contiguous refcount and use tables carved before the free list. */
  size_t ref_bytes = page_count_ * sizeof(uint16_t);
  size_t ref_pages = (ref_bytes + PAGE_SIZE - 1u) / PAGE_SIZE;
  size_t use_pages = (page_count_ + PAGE_SIZE - 1u) / PAGE_SIZE;
  contract_assert(free_start + (ref_pages + use_pages) * PAGE_SIZE +
                      PAGE_SIZE <=
                  ram_end_phys_);
  refs_ = reinterpret_cast<uint16_t*>(phys_to_virt(free_start));
  memset(refs_, 0, ref_pages * PAGE_SIZE);
  free_start += ref_pages * PAGE_SIZE;
  uses_ = reinterpret_cast<uint8_t*>(phys_to_virt(free_start));
  memset(uses_, 0, use_pages * PAGE_SIZE); /* 0 = Free */
  free_start += use_pages * PAGE_SIZE;

  /* Frames below the free list are not allocatable: kernel image, heap
   * arena, and the refs/uses tables. They are kernel-local for accounting. */
  for (uintptr_t pa = ram_base_phys_; pa < free_start; pa += PAGE_SIZE) {
    uses_[frame_index(pa)] = static_cast<uint8_t>(PageUse::Kernel);
  }

  free_list_ = nullptr;
  free_pages_ = 0;
  for (uintptr_t pa = free_start; pa + PAGE_SIZE <= ram_end_phys_;
       pa += PAGE_SIZE) {
    void* page = reinterpret_cast<void*>(phys_to_virt(pa));
    *reinterpret_cast<void**>(page) = free_list_;
    free_list_ = page;
    free_pages_++;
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
  *reinterpret_cast<void**>(page) = free_list_;
  free_list_ = page;
  free_pages_++;
}

KResult<void*> Pmm::alloc(PageUse use) {
  IrqSave lock;
  void* page = free_list_;
  if (page == nullptr) {
    return kerr_t<void*>(KError::Nomem);
  }
  free_list_ = *reinterpret_cast<void**>(page);
  free_pages_--;
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(page));
  contract_assert(in_ram(pa));
  refs_[frame_index(pa)] = 1;
  uses_[frame_index(pa)] = static_cast<uint8_t>(use);
  memset(page, 0, PAGE_SIZE);
  return page;
}

/*
 * Long runs (more than the 16-page sample below). The use table marks free
 * frames, and frame indices follow physical address, so scan for n_pages
 * consecutive free frames, then unlink exactly those from the free list.
 * Caller holds the IRQ lock. Cost is one pass over the use table plus one
 * walk of the free list, which is fine for a one-time framebuffer allocation.
 */
KResult<void*> Pmm::alloc_run_locked(size_t n_pages, PageUse use) {
  size_t run = 0;
  size_t start = 0;
  for (size_t idx = 0; idx < page_count_; idx++) {
    if (uses_[idx] == static_cast<uint8_t>(PageUse::Free)) {
      if (run == 0) {
        start = idx;
      }
      if (++run == n_pages) {
        break;
      }
    } else {
      run = 0;
    }
  }
  if (run != n_pages) {
    return kerr_t<void*>(KError::Nomem);
  }

  uintptr_t lo = ram_base_phys_ + start * PAGE_SIZE;
  uintptr_t hi = lo + n_pages * PAGE_SIZE;
  size_t removed = 0;
  void** link = &free_list_;
  while (*link != nullptr && removed < n_pages) {
    void* page = *link;
    uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(page));
    if (pa >= lo && pa < hi) {
      *link = *reinterpret_cast<void**>(page);
      removed++;
    } else {
      link = reinterpret_cast<void**>(page);
    }
  }
  contract_assert(removed == n_pages);
  free_pages_ -= n_pages;

  for (size_t i = 0; i < n_pages; i++) {
    uintptr_t pa = lo + i * PAGE_SIZE;
    refs_[start + i] = 1;
    uses_[start + i] = static_cast<uint8_t>(use);
    memset(reinterpret_cast<void*>(phys_to_virt(pa)), 0, PAGE_SIZE);
  }
  return reinterpret_cast<void*>(phys_to_virt(lo));
}

KResult<void*> Pmm::alloc_contiguous(size_t n_pages, PageUse use) {
  if (n_pages == 0) {
    return kerr_t<void*>(KError::Inval);
  }
  if (n_pages == 1) {
    return alloc(use);
  }

  IrqSave lock;
  if (free_pages_ < n_pages) {
    return kerr_t<void*>(KError::Nomem);
  }
  if (n_pages > 16) {
    return alloc_run_locked(n_pages, use);
  }

  /* Sample a bounded window of the free list, sort by PA, take a run. */
  constexpr size_t kMaxScan = 256;
  uintptr_t pas[kMaxScan];
  void* pages[kMaxScan];
  size_t n = 0;
  while (free_list_ != nullptr && n < kMaxScan) {
    void* page = free_list_;
    free_list_ = *reinterpret_cast<void**>(page);
    free_pages_--;
    pas[n] = virt_to_phys(reinterpret_cast<uintptr_t>(page));
    pages[n] = page;
    n++;
  }

  for (size_t i = 1; i < n; i++) {
    uintptr_t pa = pas[i];
    void* pg = pages[i];
    size_t j = i;
    while (j > 0 && pas[j - 1] > pa) {
      pas[j] = pas[j - 1];
      pages[j] = pages[j - 1];
      j--;
    }
    pas[j] = pa;
    pages[j] = pg;
  }

  size_t run_at = static_cast<size_t>(-1);
  for (size_t i = 0; i + n_pages <= n; i++) {
    bool ok = true;
    for (size_t j = 1; j < n_pages; j++) {
      if (pas[i + j] != pas[i] + j * PAGE_SIZE) {
        ok = false;
        break;
      }
    }
    if (ok) {
      run_at = i;
      break;
    }
  }

  if (run_at == static_cast<size_t>(-1)) {
    for (size_t i = 0; i < n; i++) {
      free_unlocked(pages[i]);
    }
    return kerr_t<void*>(KError::Nomem);
  }

  for (size_t j = 0; j < n_pages; j++) {
    void* page = pages[run_at + j];
    uintptr_t pa = pas[run_at + j];
    contract_assert(in_ram(pa));
    refs_[frame_index(pa)] = 1;
    uses_[frame_index(pa)] = static_cast<uint8_t>(use);
    memset(page, 0, PAGE_SIZE);
  }
  void* base = pages[run_at];
  for (size_t i = 0; i < n; i++) {
    if (i >= run_at && i < run_at + n_pages) {
      continue;
    }
    free_unlocked(pages[i]);
  }
  return base;
}

void Pmm::free(void* page) {
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(page));
  contract_assert(in_ram(pa));
  IrqSave lock;
  size_t idx = frame_index(pa);
  contract_assert(refs_[idx] == 1);
  refs_[idx] = 0;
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
    free_unlocked(page);
  }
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
  contract_assert(idx < page_count_);
  return static_cast<PageUse>(uses_[idx]);
}

uint16_t Pmm::refs_at(size_t idx) const {
  contract_assert(idx < page_count_);
  return refs_[idx];
}

Pmm pmm;
