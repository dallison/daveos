#include "pmm.h"

#include "board.h"

#include <stdint.h>
#include <string.h>

extern char _end[];

static uint8_t *bitmap;
static uintptr_t ram_base;
static uintptr_t ram_end;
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
  return (pa - ram_base) / PAGE_SIZE;
}

void pmm_init(void) {
  ram_base = BOARD_RAM_BASE;
  ram_end = BOARD_RAM_BASE + BOARD_RAM_SIZE;
  page_count = (ram_end - ram_base) / PAGE_SIZE;

  uintptr_t kernel_end = align_up((uintptr_t)_end, PAGE_SIZE);
  size_t bitmap_bytes = (page_count + 7u) / 8u;
  size_t bitmap_pages = (bitmap_bytes + PAGE_SIZE - 1u) / PAGE_SIZE;

  bitmap = (uint8_t *)kernel_end;
  memset(bitmap, 0xff, bitmap_pages * PAGE_SIZE); /* mark all used first */

  uintptr_t free_start = kernel_end + bitmap_pages * PAGE_SIZE;
  free_count = 0;
  for (uintptr_t pa = free_start; pa + PAGE_SIZE <= ram_end; pa += PAGE_SIZE) {
    bitmap_clear(pa_index(pa));
    free_count++;
  }
}

void *pmm_alloc(void) {
  for (size_t i = 0; i < page_count; i++) {
    if (!bitmap_test(i)) {
      bitmap_set(i);
      free_count--;
      void *page = (void *)(ram_base + i * PAGE_SIZE);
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
  uintptr_t pa = (uintptr_t)page;
  if (pa < ram_base || pa >= ram_end || (pa & (PAGE_SIZE - 1u)) != 0) {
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
