#include "pmm.h"

#include "board.h"

#include <stdint.h>
#include <string.h>

extern "C" {
extern char _end[];
}

void Pmm::init() {
  ram_base_phys_ = BOARD_RAM_BASE_PHYS;
  ram_end_phys_ = BOARD_RAM_BASE_PHYS + BOARD_RAM_SIZE;
  page_count_ = (ram_end_phys_ - ram_base_phys_) / PAGE_SIZE;

  /* _end is a high VA; convert before treating as a physical frontier. */
  uintptr_t kernel_end_phys =
      align_up(virt_to_phys(reinterpret_cast<uintptr_t>(_end)), PAGE_SIZE);
  size_t bitmap_bytes = (page_count_ + 7u) / 8u;
  size_t bitmap_pages = (bitmap_bytes + PAGE_SIZE - 1u) / PAGE_SIZE;

  bitmap_ = reinterpret_cast<uint8_t*>(phys_to_virt(kernel_end_phys));
  memset(bitmap_, 0xff, bitmap_pages * PAGE_SIZE);

  uintptr_t free_start = kernel_end_phys + bitmap_pages * PAGE_SIZE;
  free_pages_ = 0;
  for (uintptr_t pa = free_start; pa + PAGE_SIZE <= ram_end_phys_;
       pa += PAGE_SIZE) {
    bitmap_clear(pa_index(pa));
    free_pages_++;
  }
}

void* Pmm::alloc() {
  for (size_t i = 0; i < page_count_; i++) {
    if (!bitmap_test(i)) {
      bitmap_set(i);
      free_pages_--;
      uintptr_t pa = ram_base_phys_ + i * PAGE_SIZE;
      void* page = reinterpret_cast<void*>(phys_to_virt(pa));
      memset(page, 0, PAGE_SIZE);
      return page;
    }
  }
  return nullptr;
}

void Pmm::free(void* page) {
  if (page == nullptr) {
    return;
  }
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(page));
  if (pa < ram_base_phys_ || pa >= ram_end_phys_ ||
      (pa & (PAGE_SIZE - 1u)) != 0) {
    return;
  }
  size_t i = pa_index(pa);
  if (bitmap_test(i)) {
    bitmap_clear(i);
    free_pages_++;
  }
}

Pmm pmm;
