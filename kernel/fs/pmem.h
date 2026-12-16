#pragma once

#include "daveos_syscalls.h"
#include "device.h"
#include "kresult.h"

#include <cstddef>
#include <cstdint>
#include <memory>

/* Upper bound on a single pmem allocation (page-aligned). */
inline constexpr size_t PMEM_MAX_BYTES = 64u * 1024u * 1024u;

/*
 * Physically contiguous, pinned DMA buffer. Owned by a File (anon inode)
 * while the last reference is alive; pages stay mapped until munmap drops
 * the last share ref. Kernel callers may hold a unique_ptr without an fd.
 */
class PmemBuf : public Device {
 public:
  [[nodiscard]] static std::unique_ptr<PmemBuf> create(size_t size,
                                                       uint32_t flags);
  ~PmemBuf() override;

  [[nodiscard]] void* kva() const { return kva_; }
  [[nodiscard]] uintptr_t phys() const { return phys_; }
  [[nodiscard]] size_t size() const { return size_; }
  [[nodiscard]] size_t page_count() const { return n_pages_; }
  [[nodiscard]] void* page_at(size_t index) const;
  /* Heap allocations speak DMA_BUF_IOCTL_SYNC and dma-buf lseek. */
  void set_dmabuf() { dmabuf_ = true; }
  [[nodiscard]] bool is_dmabuf() const { return dmabuf_; }

  /* Cache sync over [off, off+len) within the buffer. */
  [[nodiscard]] KStatus sync(int op, size_t off, size_t len);

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] KStatus fill_status(DaveWireStatus* out) const override;
  [[nodiscard]] KResult<int64_t> ioctl(unsigned long req,
                                       uintptr_t arg) override;
  [[nodiscard]] KResult<int64_t> seek(int64_t offset, int whence) override;
  [[nodiscard]] bool seekable() const override { return dmabuf_; }
  [[nodiscard]] PmemBuf* as_pmem() override { return this; }

 private:
  PmemBuf() = default;

  void* kva_ = nullptr;
  uintptr_t phys_ = 0;
  size_t size_ = 0;
  size_t n_pages_ = 0;
  bool dmabuf_ = false;
};
