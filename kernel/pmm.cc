#include "pmm.h"

#include "board.h"
#include "irqsave.h"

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
  uintptr_t free_start =
      align_up(virt_to_phys(reinterpret_cast<uintptr_t>(_end)), PAGE_SIZE);

  free_list_ = nullptr;
  free_pages_ = 0;
  for (uintptr_t pa = free_start; pa + PAGE_SIZE <= ram_end_phys_;
       pa += PAGE_SIZE) {
    void* page = reinterpret_cast<void*>(phys_to_virt(pa));
    *reinterpret_cast<void**>(page) = free_list_;
    free_list_ = page;
    free_pages_++;
  }
}

KResult<void*> Pmm::alloc() {
  IrqSave lock;
  void* page = free_list_;
  if (page == nullptr) {
    return kerr_t<void*>(KError::Nomem);
  }
  free_list_ = *reinterpret_cast<void**>(page);
  free_pages_--;
  memset(page, 0, PAGE_SIZE);
  return page;
}

void Pmm::free(void* page) {
  if (page == nullptr) {
    return;
  }
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(page));
  if (!in_ram(pa)) {
    return;
  }
  IrqSave lock;
  *reinterpret_cast<void**>(page) = free_list_;
  free_list_ = page;
  free_pages_++;
}

Pmm pmm;
