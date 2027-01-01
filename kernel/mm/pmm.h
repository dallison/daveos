#pragma once

#include "kresult.h"

#include <cstddef>
#include <cstdint>

inline constexpr size_t PAGE_SIZE = 4096;

/*
 * What a frame holds. Set at allocation; Free while on the free list.
 * Local vs shared is not a use: it is refcount (1 = local, >1 = shared).
 */
enum class PageUse : uint8_t {
  Free = 0,
  Kernel = 1, /* page tables, driver rings, caches, kernel-owned mappings */
  User = 2,   /* EL0 anonymous, file-private, and image pages */
  Shm = 3,    /* shared-memory object pages (vnode-owned) */
  Dma = 4,    /* contiguous pinned buffers (pmem / DMA) */
  Secret = 5, /* memfd_secret: absent from the kernel direct map */
  Hole = 6,   /* non-RAM gap between disjoint banks (GPU carve-out, MMIO) */
  Unreleased = 7, /* RAM not yet linked onto the free list */
  PoolFree = 8,   /* safety user-frame pool, still unmapped */
};

/* Called with the frame still exclusive, before it is linked onto the free
 * list, so the direct map can be restored while the pointer is still ours. */
using PmmSecretRelease = void (*)(void* page);

/*
 * Physical frame allocator over board RAM.
 *
 * Free pages form an intrusive doubly-linked list in the frames themselves.
 * Alloc/free and removing a known free frame are O(1).
 *
 * Each RAM frame has a uint16_t refcount (COW / shared zero page). alloc()
 * returns a frame with ref=1; unref() frees when the count hits 0. free()
 * is for exclusive frames (page tables) and requires ref==1.
 *
 * Each frame also has a PageUse byte for accounting (see memacct.cc).
 */
class Pmm {
 public:
  void init();
  /* Hide a 2 MiB-aligned user-frame pool from the direct map. */
  void reserve_safety_pool();
  /* Link up to |n| still-unreleased frames. Returns how many were linked. */
  size_t release_some(size_t n);
  [[nodiscard]] size_t unreleased_count() const { return unreleased_pages_; }

  /* Allocate one 4K frame (high-VA kernel pointer), ref=1.
   * |zero| clears the page (default); callers that will overwrite every
   * byte can pass false to skip the memset. */
  [[nodiscard]] KResult<void*> alloc(PageUse use = PageUse::Kernel,
                                     bool zero = true);

  /* Like alloc(), but only a frame whose physical address is below |limit_pa|.
   * The Pi 4 PCIe inbound window covers a low prefix of RAM. */
  [[nodiscard]] KResult<void*> alloc_below(uintptr_t limit_pa,
                                           PageUse use = PageUse::Kernel,
                                           bool zero = true);

  /*
   * Allocate |n_pages| physically contiguous frames. Returns the kernel
   * VA of the first page (subsequent pages are at +PAGE_SIZE).
   * Needed for Subspace CCB ChannelView (lock-free protocol assumes a
   * contiguous control block mapping). |zero| as in alloc().
   */
  [[nodiscard]] KResult<void*> alloc_contiguous(
      size_t n_pages, PageUse use = PageUse::Kernel, bool zero = true);

  /* Like alloc_contiguous(), but the entire run has physical address
   * strictly below |limit_pa|. */
  [[nodiscard]] KResult<void*> alloc_contiguous_below(
      size_t n_pages, uintptr_t limit_pa, PageUse use = PageUse::Kernel,
      bool zero = true);

  /* Drop the last ref of an exclusive frame (ref must be 1). */
  void free(void* page) pre(page != nullptr);

  void ref(void* page) pre(page != nullptr);
  /* Decrement; returns the frame to the free list at 0. */
  void unref(void* page) pre(page != nullptr);

  [[nodiscard]] uint16_t refcount(void* page) const pre(page != nullptr);

  /* Retag a frame that is already allocated (e.g. a page changing role). */
  void set_use(void* page, PageUse use) pre(page != nullptr);

  /* True when |pa| is a memfd_secret frame (kernel direct map is invalid). */
  [[nodiscard]] bool is_secret(uintptr_t pa) const;

  void set_secret_release(PmmSecretRelease fn) { secret_release_ = fn; }

  /* Census access by frame index (0 .. span_count()-1). */
  [[nodiscard]] PageUse use_at(size_t idx) const;
  [[nodiscard]] uint16_t refs_at(size_t idx) const;
  [[nodiscard]] uintptr_t ram_base_phys() const { return ram_base_phys_; }

  /* Permanently pinned shared zero page (extra base ref keeps it alive). */
  [[nodiscard]] void* zero_page() const { return zero_page_; }
  [[nodiscard]] uintptr_t zero_page_phys() const;

  [[nodiscard]] size_t free_count() const {
    return free_pages_ + unreleased_pages_ + pool_free_pages_;
  }
  /* Frames kept exclusively for PageUse::Kernel so user OOM cannot starve
   * page tables, pipes, IPC, or process teardown (1/32 of RAM, 1–4 MiB). */
  [[nodiscard]] size_t kernel_reserve_count() const {
    if (total_pages_ < 4096) return 0;
    size_t r = total_pages_ / 32;
    if (r < 256) r = 256;
    if (r > 1024) r = 1024;
    return r;
  }
  /* True when user allocations are failing or about to (under 256 KiB left
   * across the user pool and main RAM above the kernel reserve). */
  [[nodiscard]] bool user_short() const {
    constexpr size_t kLow = 64;
    const size_t main_avail = free_pages_ + unreleased_pages_;
    const size_t reserve = kernel_reserve_count();
    const size_t main_user = main_avail > reserve ? main_avail - reserve : 0;
    return main_user + pool_free_pages_ < kLow;
  }
  [[nodiscard]] bool in_safety_pool(uintptr_t pa) const;
  [[nodiscard]] size_t total_count() const { return total_pages_; }
  [[nodiscard]] size_t span_count() const { return span_pages_; }

  /* True when |pa| is a page-aligned frame this allocator owns. MMIO,
   * firmware carve-outs, and RAM holes are not. */
  [[nodiscard]] bool in_ram(uintptr_t pa) const {
    return pa >= ram_base_phys_ && pa < ram_end_phys_ &&
           (pa & (PAGE_SIZE - 1u)) == 0 &&
           uses_[frame_index(pa)] != static_cast<uint8_t>(PageUse::Hole);
  }

 private:
  uintptr_t align_up(uintptr_t value, uintptr_t align) const {
    return (value + align - 1u) & ~(align - 1u);
  }

  [[nodiscard]] size_t frame_index(uintptr_t pa) const {
    return (pa - ram_base_phys_) / PAGE_SIZE;
  }

  struct FreePage {
    FreePage* next;
    FreePage* prev;
  };
  void free_unlocked(void* page);
  void release_secret(void* page, size_t idx);
  void claim_unlocked(FreePage* page, PageUse use);
  [[nodiscard]] size_t find_run_locked(size_t n_pages, size_t max_idx) const;
  size_t release_some_unlocked(size_t n);
  [[nodiscard]] bool room_unlocked(size_t n, PageUse use) const;
  void ensure_free_unlocked(size_t n);
  [[nodiscard]] bool in_pool_idx(size_t idx) const {
    return pool_active_ && idx >= pool_lo_ && idx < pool_hi_;
  }
  void unlink_free_unlocked(size_t idx);
  [[nodiscard]] void* take_pool_page_unlocked();
  [[nodiscard]] void* take_pool_run_unlocked(size_t n_pages);
  void free_pool_unlocked(size_t idx);
  void claim_pool_unlocked(size_t idx);
  void zero_hidden_page(void* page);
  [[nodiscard]] bool is_free_use(uint8_t use) const {
    return use == static_cast<uint8_t>(PageUse::Free) ||
           use == static_cast<uint8_t>(PageUse::Unreleased);
  }

  FreePage* free_list_ = nullptr;
  uintptr_t ram_base_phys_ = 0;
  uintptr_t ram_end_phys_ = 0;
  size_t span_pages_ = 0;
  size_t total_pages_ = 0;
  size_t free_pages_ = 0;
  size_t unreleased_pages_ = 0;
  size_t release_cursor_ = 0;
  size_t pool_lo_ = 0;
  size_t pool_hi_ = 0;
  size_t pool_free_pages_ = 0;
  /* One bit per pool frame, set while it is PoolFree. Hidden frames cannot
   * hold free-list links. No word below pool_hint_ has a bit set. */
  static constexpr size_t kPoolMaxPages = 131072; /* 512 MiB */
  uint64_t pool_bits_[kPoolMaxPages / 64] = {};
  size_t pool_hint_ = 0;
  bool pool_active_ = false;
  uint16_t* refs_ = nullptr;
  uint8_t* uses_ = nullptr; /* PageUse per frame */
  void* zero_page_ = nullptr;
  PmmSecretRelease secret_release_ = nullptr;
};

static_assert(KernelObject<Pmm>);

extern Pmm pmm;

