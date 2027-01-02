#pragma once

/*
 * Cache maintenance and ordering for userspace drivers whose buffers are
 * read or written by a device. Portable interface: each architecture
 * implements it in user/<arch>/dma_sync.S, which the build links in.
 */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Order all earlier memory accesses and cache maintenance before any later
 * access, as seen by devices. */
void dma_barrier(void);

/* Hand [begin, begin + len) to the device. CPU writes become visible to it,
 * and no dirty line is left that could later overwrite what it stores. Call
 * this before a device reads a buffer and before it writes one. */
void dma_sync_for_device(const void* begin, size_t len);

/* Take [begin, begin + len) back after the device wrote it, so that CPU reads
 * see the device's data. The buffer must have been handed over with
 * dma_sync_for_device() and not written by the CPU since: an implementation
 * may write dirty lines back. */
void dma_sync_for_cpu(const void* begin, size_t len);

#ifdef __cplusplus
}
#endif
