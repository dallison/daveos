#include "pmm.h"

#include "board.h"

#include <stdint.h>
#include <string.h>

extern char _end[];

static uint8_t *bitmap;
static uintptr_t ram_base_phys;
static uintptr_t ram_end_phys;
static size_t page_count;
static size_t free_count;

static uintptr_t align_up(uintptr_t value, uintptr_t align) {
  return (value + align - 1u) & ~(align - 1u);
}

static int bitmap_test(size_t index) {
  return (bitmap[index / 8u] >> (index % 8u)) & 1;
}

static void bitmap_set(size_t index) {
  bitmap[index / 8u] |= (uint8_t)(1u << (index % 8u));
}

static void bitmap_clear(size_t index) {
  bitmap[index / 8u] &= (uint8_t)~(1u << (index % 8u));
}

static size_t pa_index(uintptr_t pa) {
  return (pa - ram_base_phys) / PAGE_SIZE;
}

void pmm_init(void) {
  ram_base_phys = BOARD_RAM_BASE_PHYS;
  ram_end_phys = BOARD_RAM_BASE_PHYS + BOARD_RAM_SIZE;
  page_count = (ram_end_phys - ram_base_phys) / PAGE_SIZE;

  /* _end is a high VA; convert before treating as a physical frontier. */
  uintptr_t kernel_end_phys = align_up(virt_to_phys((uintptr_t)_end), PAGE_SIZE);
  size_t bitmap_bytes = (page_count + 7u) / 8u;
  size_t bitmap_pages = (bitmap_bytes + PAGE_SIZE - 1u) / PAGE_SIZE;

  bitmap = (uint8_t *)phys_to_virt(kernel_end_phys);
  memset(bitmap, 0xff, bitmap_pages * PAGE_SIZE);

  uintptr_t free_start = kernel_end_phys + bitmap_pages * PAGE_SIZE;
  free_count = 0;
  for (uintptr_t pa = free_start; pa + PAGE_SIZE <= ram_end_phys;
       pa += PAGE_SIZE) {
    bitmap_clear(pa_index(pa));
    free_count++;
  }
}

void *pmm_alloc(void) {
  for (size_t i = 0; i < page_count; i++) {
    if (!bitmap_test(i)) {
      bitmap_set(i);
      free_count--;
      uintptr_t pa = ram_base_phys + i * PAGE_SIZE;
      void *page = (void *)phys_to_virt(pa);
      memset(page, 0, PAGE_SIZE);
      return page;
    }
  }
  return NULL;
}

void pmm_free(void *page) {
  if (page == NULL) {
    return;
  }
  uintptr_t pa = virt_to_phys((uintptr_t)page);
  if (pa < ram_base_phys || pa >= ram_end_phys ||
      (pa & (PAGE_SIZE - 1u)) != 0) {
    return;
  }
  size_t i = pa_index(pa);
  if (bitmap_test(i)) {
    bitmap_clear(i);
    free_count++;
  }
}

size_t pmm_free_count(void) { return free_count; }

size_t pmm_total_count(void) { return page_count; }
