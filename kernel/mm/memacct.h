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

/* /proc/memmap byte: low 4 bits = PageUse, bit 7 = shared (refcount > 1). */
inline constexpr uint8_t kMapShared = 0x80;
inline constexpr uint8_t kMapUseMask = 0x0f;

/* Text for /proc/memacct. Returns bytes written (at most buflen - 1). */
size_t format_summary(char* buf, size_t buflen);

/*
 * Text for /proc/meminfo: the Linux field names that have a DaveOS meaning
 * (MemTotal, MemFree, MemAvailable, Shmem, AnonPages, PageTables, CommitLimit,
 * Committed_AS), zeros for the ones DaveOS has no equivalent of (no swap), and the
 * DaveOS-specific KernelLocal/KernelShared and KHeap* lines. Same census as
 * /proc/memacct, so the two files agree. PageTables is a subset of the
 * kernel frame lines (table frames are kernel-use frames), not an addition.
 */
size_t format_meminfo(char* buf, size_t buflen);

/* Map bytes in [0, map_size()). Returns bytes produced into |out|. */
size_t map_size();
size_t map_read(size_t offset, void* out, size_t len);

/*
 * Virtual commit (no swap). CommitLimit is the RAM size. A writable private
 * mmap or brk charges its full length unless it was MAP_NORESERVE. Shared
 * maps, read-only maps, the loaded image, and the stack window are not
 * charged: the image already holds frames, and the stack is a reservation
 * outside mmap. try_charge fails when the new total would pass the limit.
 */
[[nodiscard]] size_t commit_limit();
[[nodiscard]] size_t committed();
[[nodiscard]] bool charge_fits(size_t bytes);
[[nodiscard]] bool try_charge(size_t bytes);
void release(size_t bytes);

/* Boot self-check: categories must add up to the frame total. */
void self_check();

}  // namespace memacct
