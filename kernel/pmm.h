#pragma once

#include "kresult.h"

#include <cstddef>
#include <cstdint>

inline constexpr size_t PAGE_SIZE = 4096;

/*
 * Physical frame allocator over board RAM.
 *
 * Free pages form an intrusive singly-linked stack: the first word of each
 * free page holds the kernel VA of the next free page (or null). Alloc/free
 * are O(1).
 *
 * Each RAM frame has a uint16_t refcount (COW / shared zero page). alloc()
 * returns a frame with ref=1; unref() frees when the count hits 0. free()
 * is for exclusive frames (page tables) and requires ref==1.
 */
class Pmm {
 public:
  void init();

  /* Allocate one zeroed 4K frame (high-VA kernel pointer), ref=1. */
  [[nodiscard]] KResult<void*> alloc();

  /*
   * Allocate |n_pages| physically contiguous zeroed frames. Returns the
   * kernel VA of the first page (subsequent pages are at +PAGE_SIZE).
   * Needed for Subspace CCB ChannelView (lock-free protocol assumes a
   * contiguous control block mapping).
   */
  [[nodiscard]] KResult<void*> alloc_contiguous(size_t n_pages);

  /* Drop the last ref of an exclusive frame (ref must be 1). */
  void free(void* page) pre(page != nullptr);

  void ref(void* page) pre(page != nullptr);
  /* Decrement; returns the frame to the free list at 0. */
  void unref(void* page) pre(page != nullptr);

  [[nodiscard]] uint16_t refcount(void* page) const pre(page != nullptr);

  /* Permanently pinned shared zero page (extra base ref keeps it alive). */
  [[nodiscard]] void* zero_page() const { return zero_page_; }
  [[nodiscard]] uintptr_t zero_page_phys() const;

  [[nodiscard]] size_t free_count() const { return free_pages_; }
  [[nodiscard]] size_t total_count() const { return page_count_; }

 private:
  uintptr_t align_up(uintptr_t value, uintptr_t align) const {
    return (value + align - 1u) & ~(align - 1u);
  }

  bool in_ram(uintptr_t pa) const {
    return pa >= ram_base_phys_ && pa < ram_end_phys_ &&
           (pa & (PAGE_SIZE - 1u)) == 0;
  }

  [[nodiscard]] size_t frame_index(uintptr_t pa) const {
    return (pa - ram_base_phys_) / PAGE_SIZE;
  }

  void free_unlocked(void* page);

  void* free_list_ = nullptr;
  uintptr_t ram_base_phys_ = 0;
  uintptr_t ram_end_phys_ = 0;
  size_t page_count_ = 0;
  size_t free_pages_ = 0;
  uint16_t* refs_ = nullptr;
  void* zero_page_ = nullptr;
};

static_assert(KernelObject<Pmm>);

extern Pmm pmm;

