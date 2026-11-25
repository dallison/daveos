#ifndef DAVEOS_PMM_H_
#define DAVEOS_PMM_H_

#include <stddef.h>
#include <stdint.h>

inline constexpr size_t PAGE_SIZE = 4096;

/* Physical frame allocator over board RAM. */
class Pmm {
 public:
  void init();

  /* Allocate one zeroed 4K frame. Returns a high-VA kernel pointer, or null. */
  void* alloc();

  void free(void* page);

  size_t free_count() const { return free_pages_; }
  size_t total_count() const { return page_count_; }

 private:
  uintptr_t align_up(uintptr_t value, uintptr_t align) const {
    return (value + align - 1u) & ~(align - 1u);
  }
  int bitmap_test(size_t index) const {
    return (bitmap_[index / 8u] >> (index % 8u)) & 1;
  }
  void bitmap_set(size_t index) {
    bitmap_[index / 8u] |= static_cast<uint8_t>(1u << (index % 8u));
  }
  void bitmap_clear(size_t index) {
    bitmap_[index / 8u] &= static_cast<uint8_t>(~(1u << (index % 8u)));
  }
  size_t pa_index(uintptr_t pa) const {
    return (pa - ram_base_phys_) / PAGE_SIZE;
  }

  uint8_t* bitmap_ = nullptr;
  uintptr_t ram_base_phys_ = 0;
  uintptr_t ram_end_phys_ = 0;
  size_t page_count_ = 0;
  size_t free_pages_ = 0;
};

extern Pmm pmm;

#endif /* DAVEOS_PMM_H_ */
