#include "pmem.h"

#include "board.h"
#include "cpu.h"
#include "dmabuf.h"
#include "pmm.h"
#include "uaccess.h"
#include "vfs.h"

#include <new>
#include <string.h>

std::unique_ptr<PmemBuf> PmemBuf::create(size_t size, uint32_t flags) {
  if (size == 0 || size > PMEM_MAX_BYTES) {
    return nullptr;
  }
  if ((flags & ~DAVEOS_PMEM_CLOEXEC) != 0) {
    return nullptr;
  }
  size_t n_pages = (size + PAGE_SIZE - 1u) / PAGE_SIZE;
  auto base = pmm.alloc_contiguous(n_pages, PageUse::Dma);
  if (!base) {
    return nullptr;
  }
  auto buf = std::unique_ptr<PmemBuf>(new (std::nothrow) PmemBuf());
  if (!buf) {
    for (size_t i = 0; i < n_pages; i++) {
      void* page = reinterpret_cast<void*>(
          reinterpret_cast<uintptr_t>(*base) + i * PAGE_SIZE);
      pmm.free(page);
    }
    return nullptr;
  }
  buf->kva_ = *base;
  buf->phys_ = virt_to_phys(reinterpret_cast<uintptr_t>(*base));
  buf->n_pages_ = n_pages;
  buf->size_ = n_pages * PAGE_SIZE;
  memset(buf->kva_, 0, buf->size_);
  return buf;
}

PmemBuf::~PmemBuf() {
  if (kva_ == nullptr) {
    return;
  }
  for (size_t i = 0; i < n_pages_; i++) {
    void* page = reinterpret_cast<void*>(
        reinterpret_cast<uintptr_t>(kva_) + i * PAGE_SIZE);
    pmm.unref(page);
  }
  kva_ = nullptr;
  phys_ = 0;
  size_ = 0;
  n_pages_ = 0;
}

void* PmemBuf::page_at(size_t index) const {
  if (kva_ == nullptr || index >= n_pages_) {
    return nullptr;
  }
  return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(kva_) +
                                 index * PAGE_SIZE);
}

KStatus PmemBuf::sync(int op, size_t off, size_t len) {
  if (kva_ == nullptr) {
    return kerr(KError::Inval);
  }
  if (len == 0) {
    return kok();
  }
  if (off > size_ || len > size_ - off) {
    return kerr(KError::Inval);
  }
  if (op != DAVEOS_PMEM_SYNC_CLEAN && op != DAVEOS_PMEM_SYNC_INVAL &&
      op != DAVEOS_PMEM_SYNC_FLUSH) {
    return kerr(KError::Inval);
  }
  uintptr_t start = reinterpret_cast<uintptr_t>(kva_) + off;
  uintptr_t end = start + len;
  /* Line-sized steps; cpu_dcache_*_va operates on one cache line. */
  constexpr uintptr_t kLine = 64;
  uintptr_t a = start & ~(kLine - 1u);
  for (; a < end; a += kLine) {
    if (op == DAVEOS_PMEM_SYNC_CLEAN || op == DAVEOS_PMEM_SYNC_FLUSH) {
      cpu_dcache_clean_va(a);
    }
    if (op == DAVEOS_PMEM_SYNC_INVAL || op == DAVEOS_PMEM_SYNC_FLUSH) {
      cpu_dcache_invalidate_va(a);
    }
  }
  return kok();
}

KResult<int64_t> PmemBuf::ioctl(unsigned long req, uintptr_t arg) {
  if (!dmabuf_ || req != DMA_BUF_IOCTL_SYNC) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (arg == 0) {
    return kerr_t<int64_t>(KError::Fault);
  }
  dma_buf_sync handoff{};
  if (!UAccess::copyin(&handoff, arg, sizeof(handoff))) {
    return kerr_t<int64_t>(KError::Fault);
  }
  if ((handoff.flags & ~DMA_BUF_SYNC_VALID_FLAGS_MASK) != 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  const uint64_t rw = handoff.flags & DMA_BUF_SYNC_RW;
  if (rw == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  /* START|READ drops stale lines before the CPU reads device data.
   * END|WRITE writes CPU stores back before the device reads them.
   * START|WRITE and END|READ do not move cache lines. */
  const bool end = (handoff.flags & DMA_BUF_SYNC_END) != 0;
  int op = 0;
  if (!end && (rw & DMA_BUF_SYNC_READ) != 0) {
    op = DAVEOS_PMEM_SYNC_INVAL;
  } else if (end && (rw & DMA_BUF_SYNC_WRITE) != 0) {
    op = DAVEOS_PMEM_SYNC_CLEAN;
  } else {
    return int64_t{0};
  }
  if (auto st = sync(op, 0, size_); !st) {
    return kerr_t<int64_t>(st.error());
  }
  return int64_t{0};
}

KResult<int64_t> PmemBuf::seek(int64_t offset, int whence) {
  if (!dmabuf_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  int64_t base = 0;
  if (whence == 2) { /* SEEK_END */
    base = static_cast<int64_t>(size_);
  } else if (whence != 0) { /* SEEK_SET only; SEEK_CUR is rejected */
    return kerr_t<int64_t>(KError::Inval);
  }
  const int64_t neu = base + offset;
  if (neu < 0 || static_cast<uint64_t>(neu) > size_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return neu;
}

uint32_t PmemBuf::mode() const { return VFS_S_IFREG | 0600; }

KStatus PmemBuf::fill_status(DaveWireStatus* out) const {
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  memset(out, 0, sizeof(*out));
  out->device = 1;
  out->inode = reinterpret_cast<uintptr_t>(this);
  out->hard_link_count = 1;
  out->mode = mode();
  out->size = size_;
  return kok();
}
