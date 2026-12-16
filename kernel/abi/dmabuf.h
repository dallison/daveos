#pragma once

/*
 * Linux dma-buf and dma-heap UAPI.
 *
 * /dev/dma_heap/system ioctl DMA_HEAP_IOCTL_ALLOC returns a dma-buf fd.
 * That fd is mmap(MAP_SHARED), lseek(SEEK_END) reports the page-rounded
 * size, and DMA_BUF_IOCTL_SYNC does the CPU/device cache handoff.
 * The numbers are the Linux _IOC encodings, so a program written against
 * linux/dma-heap.h and linux/dma-buf.h uses the same request values.
 *
 *   DMA_HEAP_IOCTL_ALLOC = _IOWR('H', 0, struct dma_heap_allocation_data)
 *   DMA_BUF_IOCTL_SYNC   = _IOW('b', 0, struct dma_buf_sync)
 */

#include <stdint.h>

struct dma_heap_allocation_data {
  uint64_t len;
  uint32_t fd;
  uint32_t fd_flags;
  uint64_t heap_flags;
};

/* O_CLOEXEC (02000000) and O_ACCMODE. Any other fd_flags bit is rejected.
 * heap_flags must be 0; the system heap has no allocation flags. */
#define DMA_HEAP_FD_CLOEXEC 0x80000u
#define DMA_HEAP_VALID_FD_FLAGS (DMA_HEAP_FD_CLOEXEC | 3u)
#define DMA_HEAP_IOCTL_ALLOC 0xC0184800u

struct dma_buf_sync {
  uint64_t flags;
};

#define DMA_BUF_SYNC_READ (1u << 0)
#define DMA_BUF_SYNC_WRITE (2u << 0)
#define DMA_BUF_SYNC_RW (DMA_BUF_SYNC_READ | DMA_BUF_SYNC_WRITE)
#define DMA_BUF_SYNC_START (0u << 2)
#define DMA_BUF_SYNC_END (1u << 2)
#define DMA_BUF_SYNC_VALID_FLAGS_MASK (DMA_BUF_SYNC_RW | DMA_BUF_SYNC_END)
#define DMA_BUF_IOCTL_SYNC 0x40086200u
