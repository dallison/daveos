#include "pmm.h"

#include "oom.h"

#include "board.h"
#include "directmap.h"
#include "irqsave.h"
#include "physmem.h"
#include "safety.h"

#include <stdio.h>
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

  /* Leave most RAM unreleased. Linking every frame walks all of physical
   * memory and dominated boot on a 4 GiB machine. Bank 0 is released first
   * so early DMA allocations stay below 1 GiB. The rest is linked on demand
   * and by a background thread after the scheduler starts. */
  PhysMem::Region dtb = PhysMem::dtb_phys_range();
  free_list_ = nullptr;
  free_pages_ = 0;
  unreleased_pages_ = 0;
  release_cursor_ = 0;
  for (size_t ri = 0; ri < PhysMem::region_count(); ++ri) {
    PhysMem::Region r = PhysMem::region(ri);
    uintptr_t start = (ri == 0 && free_start > r.base) ? free_start : r.base;
    for (uintptr_t pa = start; pa + PAGE_SIZE <= r.end; pa += PAGE_SIZE) {
      total_pages_++;
      if (dtb.end > dtb.base && pa >= dtb.base && pa < dtb.end) {
        uses_[frame_index(pa)] = static_cast<uint8_t>(PageUse::Kernel);
        continue;
      }
      uses_[frame_index(pa)] = static_cast<uint8_t>(PageUse::Unreleased);
      unreleased_pages_++;
    }
  }
  /* 256 MiB is enough for kernel bring-up, the ext4 cache, and AdAstra. */
  release_some_unlocked(65536);

  /* Shared zero page: base ref=1 pins it for the lifetime of the kernel.
   * ref/unref are no-ops on it so large COW anon maps cannot overflow the
   * uint16_t refcount (a 256 MiB+ zero-backed map would otherwise assert). */
  auto zp = alloc();
  contract_assert(zp.has_value());
  zero_page_ = *zp;
}

void Pmm::unlink_free_unlocked(size_t idx) {
  auto* page = reinterpret_cast<FreePage*>(
      phys_to_virt(ram_base_phys_ + idx * PAGE_SIZE));
  if (page->prev != nullptr) {
    page->prev->next = page->next;
  } else {
    free_list_ = page->next;
  }
  if (page->next != nullptr) {
    page->next->prev = page->prev;
  }
  --free_pages_;
}

void Pmm::reserve_safety_pool() {
  constexpr size_t kTwoMiBPages = 512;
  size_t want = kPoolMaxPages;
  if (want > span_pages_ / 2) {
    want = (span_pages_ / 2) & ~(kTwoMiBPages - 1);
  }
  if (want < kTwoMiBPages) {
    return;
  }
  size_t hi = span_pages_;
  while (hi >= want) {
    size_t lo = hi - want;
    uintptr_t lo_pa = ram_base_phys_ + lo * PAGE_SIZE;
    if ((lo_pa & ((kTwoMiBPages * PAGE_SIZE) - 1)) != 0) {
      --hi;
      continue;
    }
    bool ok = true;
    for (size_t idx = lo; idx < hi; ++idx) {
      uint8_t use = uses_[idx];
      if (use != static_cast<uint8_t>(PageUse::Unreleased) &&
          use != static_cast<uint8_t>(PageUse::Free)) {
        ok = false;
        hi = idx;
        break;
      }
    }
    if (!ok) {
      continue;
    }
    for (size_t idx = lo; idx < hi; ++idx) {
      uintptr_t pa = ram_base_phys_ + idx * PAGE_SIZE;
      void* page = reinterpret_cast<void*>(phys_to_virt(pa));
      if (uses_[idx] == static_cast<uint8_t>(PageUse::Unreleased)) {
        unreleased_pages_--;
      } else {
        unlink_free_unlocked(idx);
      }
      uses_[idx] = static_cast<uint8_t>(PageUse::PoolFree);
      refs_[idx] = 0;
      (void)directmap.hide(page);
    }
    pool_lo_ = lo;
    pool_hi_ = hi;
    pool_free_pages_ = want;
    for (size_t i = 0; i < want / 64; ++i) {
      pool_bits_[i] = ~uint64_t{0}; /* |want| is a multiple of 512 */
    }
    pool_hint_ = 0;
    pool_active_ = true;
    printf("safety: user pool %lx-%lx pages=%lu\n", (unsigned long)lo_pa,
           (unsigned long)(ram_base_phys_ + hi * PAGE_SIZE),
           (unsigned long)want);
    return;
  }
}

bool Pmm::in_safety_pool(uintptr_t pa) const {
  if (!pool_active_ || pa < ram_base_phys_) {
    return false;
  }
  size_t idx = (pa - ram_base_phys_) / PAGE_SIZE;
  return in_pool_idx(idx);
}

void Pmm::claim_pool_unlocked(size_t idx) {
  const size_t bit = idx - pool_lo_;
  contract_assert(uses_[idx] == static_cast<uint8_t>(PageUse::PoolFree));
  pool_bits_[bit / 64] &= ~(uint64_t{1} << (bit % 64));
  uses_[idx] = static_cast<uint8_t>(PageUse::User);
  refs_[idx] = 1;
  pool_free_pages_--;
}

void* Pmm::take_pool_page_unlocked() {
  if (!pool_active_ || pool_free_pages_ == 0) {
    return nullptr;
  }
  const size_t words = (pool_hi_ - pool_lo_) / 64;
  while (pool_hint_ < words && pool_bits_[pool_hint_] == 0) {
    ++pool_hint_;
  }
  if (pool_hint_ == words) {
    return nullptr;
  }
  const size_t idx = pool_lo_ + pool_hint_ * 64 +
                     static_cast<size_t>(__builtin_ctzll(pool_bits_[pool_hint_]));
  claim_pool_unlocked(idx);
  return reinterpret_cast<void*>(
      phys_to_virt(ram_base_phys_ + idx * PAGE_SIZE));
}

void* Pmm::take_pool_run_unlocked(size_t n_pages) {
  if (!pool_active_ || n_pages == 0 || pool_free_pages_ < n_pages) {
    return nullptr;
  }
  const size_t pages = pool_hi_ - pool_lo_;
  size_t run = 0;
  for (size_t bit = pool_hint_ * 64; bit < pages;) {
    const uint64_t word = pool_bits_[bit / 64];
    if (bit % 64 == 0 && word == 0) {
      run = 0;
      bit += 64;
      continue;
    }
    run = ((word >> (bit % 64)) & 1u) != 0 ? run + 1 : 0;
    ++bit;
    if (run == n_pages) {
      const size_t start = pool_lo_ + bit - n_pages;
      for (size_t i = 0; i < n_pages; ++i) {
        claim_pool_unlocked(start + i);
      }
      return reinterpret_cast<void*>(
          phys_to_virt(ram_base_phys_ + start * PAGE_SIZE));
    }
  }
  return nullptr;
}

void Pmm::free_pool_unlocked(size_t idx) {
  const size_t bit = idx - pool_lo_;
  uses_[idx] = static_cast<uint8_t>(PageUse::PoolFree);
  refs_[idx] = 0;
  pool_bits_[bit / 64] |= uint64_t{1} << (bit % 64);
  if (bit / 64 < pool_hint_) {
    pool_hint_ = bit / 64;
  }
  pool_free_pages_++;
}

void Pmm::zero_hidden_page(void* page) {
  FramePin pin(page);
  if (pin.get() != nullptr) {
    memset(pin.get(), 0, PAGE_SIZE);
  }
}

uintptr_t Pmm::zero_page_phys() const {
  return virt_to_phys(reinterpret_cast<uintptr_t>(zero_page_));
}

size_t Pmm::release_some_unlocked(size_t n) {
  if (n == 0 || unreleased_pages_ == 0) {
    return 0;
  }
  size_t linked = 0;
  constexpr uint8_t unreleased = static_cast<uint8_t>(PageUse::Unreleased);
  while (linked < n && unreleased_pages_ > 0 && release_cursor_ < span_pages_) {
    const size_t idx = release_cursor_++;
    if (uses_[idx] != unreleased) {
      continue;
    }
    const uintptr_t pa = ram_base_phys_ + idx * PAGE_SIZE;
    free_unlocked(reinterpret_cast<void*>(phys_to_virt(pa)));
    unreleased_pages_--;
    linked++;
  }
  return linked;
}

void Pmm::ensure_free_unlocked(size_t n) {
  while (free_pages_ < n && unreleased_pages_ > 0) {
    if (release_some_unlocked(n - free_pages_) == 0) {
      break;
    }
  }
}

size_t Pmm::release_some(size_t n) {
  IrqSave lock;
  return release_some_unlocked(n);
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

/* Every failed allocation is noted on the calling thread, so the syscall or
 * fault that needed the frame can free memory and try again. */
static KResult<void*> no_frames() {
  OomKiller::note_shortage();
  return kerr_t<void*>(KError::Nomem);
}

/* A run or a low frame can be missing with plenty of memory free. Killing
 * something would not help then. */
static KResult<void*> no_run() {
  if (pmm.user_short()) {
    OomKiller::note_shortage();
  }
  return kerr_t<void*>(KError::Nomem);
}

bool Pmm::room_unlocked(size_t n, PageUse use) const {
  const size_t avail = free_pages_ + unreleased_pages_;
  if (use == PageUse::Kernel) {
    return avail >= n;
  }
  const size_t floor = kernel_reserve_count();
  if (avail >= n + floor) {
    return true;
  }
  if (!OomKiller::may_use_reserve() || avail < n + floor / 2) {
    return false;
  }
  OomKiller::note_shortage();
  return true;
}

KResult<void*> Pmm::alloc(PageUse use, bool zero) {
  if (use == PageUse::User && pool_active_) {
    void* page = nullptr;
    {
      IrqSave lock;
      page = take_pool_page_unlocked();
    }
    if (page != nullptr) {
      if (zero) {
        zero_hidden_page(page);
      }
      return page;
    }
    /* Pool is full: spill into the main free list below, which still
     * respects kernel_reserve_count() and hides the User frame. */
  }
  IrqSave lock;
  if (!room_unlocked(1, use)) {
    return no_frames();
  }
  ensure_free_unlocked(1);
  FreePage* page = free_list_;
  if (page == nullptr) {
    return no_frames();
  }
  claim_unlocked(page, use);
  if (zero) {
    memset(page, 0, PAGE_SIZE);
  }
  if (use == PageUse::User) {
    (void)directmap.hide(page);
  }
  return page;
}

KResult<void*> Pmm::alloc_below(uintptr_t limit_pa, PageUse use, bool zero) {
  void* got = nullptr;
  {
    IrqSave lock;
    if (limit_pa <= ram_base_phys_ || !room_unlocked(1, use)) {
      return no_run();
    }
    size_t max_idx = (limit_pa - ram_base_phys_) / PAGE_SIZE;
    if (max_idx > span_pages_) {
      max_idx = span_pages_;
    }
    ensure_free_unlocked(1);
    constexpr uint8_t free = static_cast<uint8_t>(PageUse::Free);
    bool released_below = false;
    for (size_t i = 0; i < max_idx; ++i) {
      if (uses_[i] == static_cast<uint8_t>(PageUse::Unreleased) &&
          !released_below) {
        /* DMA wants a low frame. Link unreleased pages in this range. */
        for (size_t j = i; j < max_idx; ++j) {
          if (uses_[j] == static_cast<uint8_t>(PageUse::Unreleased)) {
            const uintptr_t pa = ram_base_phys_ + j * PAGE_SIZE;
            free_unlocked(reinterpret_cast<void*>(phys_to_virt(pa)));
            unreleased_pages_--;
          }
        }
        released_below = true;
      }
      if (uses_[i] == free) {
        auto* page = reinterpret_cast<FreePage*>(
            phys_to_virt(ram_base_phys_ + i * PAGE_SIZE));
        claim_unlocked(page, use);
        if (zero) {
          memset(page, 0, PAGE_SIZE);
        }
        got = page;
        break;
      }
    }
  }
  if (got == nullptr) {
    return no_run();
  }
  if (use == PageUse::User) {
    (void)directmap.hide(got);
  }
  return got;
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
  if (use == PageUse::User && pool_active_) {
    void* base = nullptr;
    {
      IrqSave lock;
      base = take_pool_run_unlocked(n_pages);
    }
    if (base != nullptr) {
      if (zero) {
        for (size_t i = 0; i < n_pages; ++i) {
          zero_hidden_page(static_cast<uint8_t*>(base) + i * PAGE_SIZE);
        }
      }
      return base;
    }
    /* Pool has no contiguous run of |n_pages|: spill into the main free list. */
  }

  IrqSave lock;
  if (!room_unlocked(n_pages, use)) {
    return no_run();
  }
  ensure_free_unlocked(n_pages);
  if (free_pages_ < n_pages) {
    return no_run();
  }
  size_t start = find_run_locked(n_pages, span_pages_);
  if (start == span_pages_ && unreleased_pages_ > 0) {
    release_some_unlocked(unreleased_pages_);
    start = find_run_locked(n_pages, span_pages_);
  }
  if (start == span_pages_) {
    return no_run();
  }
  uintptr_t base = phys_to_virt(ram_base_phys_ + start * PAGE_SIZE);
  for (size_t i = 0; i < n_pages; ++i) {
    claim_unlocked(reinterpret_cast<FreePage*>(base + i * PAGE_SIZE), use);
  }
  if (zero) {
    memset(reinterpret_cast<void*>(base), 0, n_pages * PAGE_SIZE);
  }
  if (use == PageUse::User) {
    for (size_t i = 0; i < n_pages; ++i) {
      (void)directmap.hide(reinterpret_cast<uint8_t*>(base) + i * PAGE_SIZE);
    }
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
  if (limit_pa <= ram_base_phys_ || !room_unlocked(n_pages, use)) {
    return no_run();
  }
  size_t max_idx = (limit_pa - ram_base_phys_) / PAGE_SIZE;
  if (max_idx > span_pages_) {
    max_idx = span_pages_;
  }
  ensure_free_unlocked(n_pages);
  size_t start = find_run_locked(n_pages, max_idx);
  if (start == span_pages_ && unreleased_pages_ > 0) {
    release_some_unlocked(unreleased_pages_);
    start = find_run_locked(n_pages, max_idx);
  }
  if (start == span_pages_) {
    return no_run();
  }
  uintptr_t base = phys_to_virt(ram_base_phys_ + start * PAGE_SIZE);
  for (size_t i = 0; i < n_pages; ++i) {
    claim_unlocked(reinterpret_cast<FreePage*>(base + i * PAGE_SIZE), use);
  }
  if (zero) {
    memset(reinterpret_cast<void*>(base), 0, n_pages * PAGE_SIZE);
  }
  if (use == PageUse::User) {
    for (size_t i = 0; i < n_pages; ++i) {
      (void)directmap.hide(reinterpret_cast<uint8_t*>(base) + i * PAGE_SIZE);
    }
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
  bool reveal = false;
  {
    IrqSave lock;
    size_t idx = frame_index(pa);
    contract_assert(refs_[idx] == 1);
    refs_[idx] = 0;
    reveal = uses_[idx] == static_cast<uint8_t>(PageUse::User);
    release_secret(page, idx);
    if (reveal && in_pool_idx(idx)) {
      free_pool_unlocked(idx);
      reveal = false;
    } else if (!reveal) {
      free_unlocked(page);
    } else {
      uses_[idx] = static_cast<uint8_t>(PageUse::Kernel);
    }
  }
  if (reveal) {
    directmap.reveal(page);
    IrqSave lock;
    free_unlocked(page);
  }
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
  bool reveal = false;
  {
    IrqSave lock;
    size_t idx = frame_index(pa);
    contract_assert(refs_[idx] > 0);
    refs_[idx]--;
    if (refs_[idx] != 0) {
      return;
    }
    reveal = uses_[idx] == static_cast<uint8_t>(PageUse::User);
    release_secret(page, idx);
    if (reveal && in_pool_idx(idx)) {
      free_pool_unlocked(idx);
      reveal = false;
    } else if (!reveal) {
      free_unlocked(page);
    } else {
      uses_[idx] = static_cast<uint8_t>(PageUse::Kernel);
    }
  }
  if (reveal) {
    directmap.reveal(page);
    IrqSave lock;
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
