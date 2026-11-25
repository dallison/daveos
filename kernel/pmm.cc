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

  /* Contiguous refcount table carved before the free list is built. */
  size_t ref_bytes = page_count_ * sizeof(uint16_t);
  size_t ref_pages = (ref_bytes + PAGE_SIZE - 1u) / PAGE_SIZE;
  contract_assert(free_start + ref_pages * PAGE_SIZE + PAGE_SIZE <=
                   ram_end_phys_);
  refs_ = reinterpret_cast<uint16_t*>(phys_to_virt(free_start));
  memset(refs_, 0, ref_pages * PAGE_SIZE);
  free_start += ref_pages * PAGE_SIZE;

  free_list_ = nullptr;
  free_pages_ = 0;
  for (uintptr_t pa = free_start; pa + PAGE_SIZE <= ram_end_phys_;
       pa += PAGE_SIZE) {
    void* page = reinterpret_cast<void*>(phys_to_virt(pa));
    *reinterpret_cast<void**>(page) = free_list_;
    free_list_ = page;
    free_pages_++;
  }

  /* Shared zero page: base ref=1 pins it for the lifetime of the kernel. */
  auto zp = alloc();
  contract_assert(zp.has_value());
  zero_page_ = *zp;
}

uintptr_t Pmm::zero_page_phys() const {
  return virt_to_phys(reinterpret_cast<uintptr_t>(zero_page_));
}

void Pmm::free_unlocked(void* page) {
  *reinterpret_cast<void**>(page) = free_list_;
  free_list_ = page;
  free_pages_++;
}

KResult<void*> Pmm::alloc() {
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
  memset(page, 0, PAGE_SIZE);
  return page;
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
  uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(page));
  contract_assert(in_ram(pa));
  IrqSave lock;
  size_t idx = frame_index(pa);
  contract_assert(refs_[idx] > 0);
  contract_assert(refs_[idx] < 0xffffu);
  refs_[idx]++;
}

void Pmm::unref(void* page) {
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

Pmm pmm;
