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

  /* Cache sync over [off, off+len) within the buffer. */
  [[nodiscard]] KStatus sync(int op, size_t off, size_t len);

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] KStatus fill_status(DaveWireStatus* out) const override;
  [[nodiscard]] PmemBuf* as_pmem() override { return this; }

 private:
  PmemBuf() = default;

  void* kva_ = nullptr;
  uintptr_t phys_ = 0;
  size_t size_ = 0;
  size_t n_pages_ = 0;
};
