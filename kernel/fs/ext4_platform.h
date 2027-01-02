#pragma once

#include "kresult.h"

#ifdef DAVEOS_EXT4_SERVICE
#include <stdlib.h>
#include <time.h>
#else
#include "pmm.h"
#include "timer.h"
#endif

/* Cache, bounce and journal buffers. A contiguous allocation must be freed
 * as a unit in userspace, but one physical frame at a time in the kernel. */
namespace ext4_platform {

#ifdef DAVEOS_EXT4_SERVICE
inline constexpr size_t page_size = 4096;

inline KResult<void*> allocate(size_t pages = 1, bool zero = true) {
  void* p = zero ? calloc(pages, page_size) : malloc(pages * page_size);
  if (!p) return kerr_t<void*>(KError::Nomem);
  return p;
}

inline void release(void* p, size_t = 1) { free(p); }

inline int64_t now_ns() {
  timespec ts{};
  clock_gettime(CLOCK_REALTIME, &ts);
  return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}
#else
inline constexpr size_t page_size = PAGE_SIZE;

inline KResult<void*> allocate(size_t pages = 1, bool zero = true) {
  if (pages == 1) return pmm.alloc(PageUse::Kernel, zero);
  return pmm.alloc_contiguous(pages, PageUse::Kernel, zero);
}

inline void release(void* p, size_t pages = 1) {
  for (size_t i = 0; i < pages; ++i) {
    pmm.free(static_cast<uint8_t*>(p) + i * page_size);
  }
}

inline int64_t now_ns() { return static_cast<int64_t>(timer.realtime_ns()); }
#endif

}  // namespace ext4_platform
