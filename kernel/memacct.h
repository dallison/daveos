#pragma once

#include <cstddef>
#include <cstdint>

/*
 * Physical memory accounting (TODO 140).
 *
 * Frames: every RAM frame is one PageUse (kernel, user, shm, free) plus its
 * refcount. Local means refcount 1; shared means refcount > 1.
 *
 * Kernel heap: pipe buffers and network buffers come from the malloc arena,
 * not from frames. They are counted in bytes here; the rest of the arena is
 * reported as "other".
 *
 * /proc/memacct  summary, per-process table (text)
 * /proc/memmap   one byte per frame, index 0 = RAM base (binary)
 */
namespace memacct {

/* Kernel heap consumers tracked by bytes. */
enum class HeapUse : uint8_t {
  Pipe = 0,
  Net = 1,
  kCount = 2,
};

void heap_add(HeapUse use, size_t bytes);
void heap_sub(HeapUse use, size_t bytes);

/* /proc/memmap byte: low 2 bits = PageUse, bit 2 = shared (refcount > 1). */
inline constexpr uint8_t kMapShared = 4;
inline constexpr uint8_t kMapUseMask = 3;

/* Text for /proc/memacct. Returns bytes written (at most buflen - 1). */
size_t format_summary(char* buf, size_t buflen);

/* Map bytes in [0, map_size()). Returns bytes produced into |out|. */
size_t map_size();
size_t map_read(size_t offset, void* out, size_t len);

/* Boot self-check: categories must add up to the frame total. */
void self_check();

}  // namespace memacct
