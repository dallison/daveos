#ifndef DAVEOS_PMM_H_
#define DAVEOS_PMM_H_

#include <stddef.h>
#include <stdint.h>

/* Physical frame allocator. */
class Pmm {
 public:
  static constexpr size_t kPageSize = 4096;

  static void init();

  /* Allocate one zeroed 4K frame. Returns a high-VA kernel pointer, or null. */
  static void* alloc();

  static void free(void* page);

  /* Pages free / total in the managed RAM pool (after kernel image). */
  static size_t free_count();
  static size_t total_count();
};

/* Convenience alias retained from the C API. */
inline constexpr size_t PAGE_SIZE = Pmm::kPageSize;

#endif /* DAVEOS_PMM_H_ */
