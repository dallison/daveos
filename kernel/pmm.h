#ifndef DAVEOS_PMM_H_
#define DAVEOS_PMM_H_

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
 */
class Pmm {
 public:
  void init();

  /* Allocate one zeroed 4K frame (high-VA kernel pointer). */
  [[nodiscard]] KResult<void*> alloc();

  void free(void* page) pre(page != nullptr);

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

  void* free_list_ = nullptr;
  uintptr_t ram_base_phys_ = 0;
  uintptr_t ram_end_phys_ = 0;
  size_t page_count_ = 0;
  size_t free_pages_ = 0;
};

static_assert(KernelObject<Pmm>);

extern Pmm pmm;

#endif /* DAVEOS_PMM_H_ */
