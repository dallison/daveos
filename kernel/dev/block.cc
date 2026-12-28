#include "block.h"

#include "cgroup.h"
#include "pmm.h"
#include "thread.h"

#include <new>
#include <string.h>

namespace {
constexpr size_t k_blocks_per_page = PAGE_SIZE / BLOCK_SIZE;
}

std::unique_ptr<RamDisk> RamDisk::create(uint32_t nblocks) {
  if (nblocks == 0 || (nblocks % k_blocks_per_page) != 0) {
    return nullptr;
  }
  auto disk = std::unique_ptr<RamDisk>(new (std::nothrow) RamDisk());
  if (!disk) {
    return nullptr;
  }
  uint32_t npages = nblocks / static_cast<uint32_t>(k_blocks_per_page);
  disk->pages_.reset(new (std::nothrow) void*[npages]);
  if (!disk->pages_) {
    return nullptr;
  }
  memset(disk->pages_.get(), 0, sizeof(void*) * npages);
  for (uint32_t i = 0; i < npages; i++) {
    auto page = pmm.alloc();
    if (!page) {
      disk->npages_ = i;
      return nullptr; /* destructor frees what we got */
    }
    disk->pages_[i] = *page;
  }
  disk->npages_ = npages;
  disk->nblocks_ = nblocks;
  return disk;
}

RamDisk::~RamDisk() {
  if (!pages_) {
    return;
  }
  for (uint32_t i = 0; i < npages_; i++) {
    if (pages_[i] != nullptr) {
      pmm.free(pages_[i]);
      pages_[i] = nullptr;
    }
  }
}

void* RamDisk::block_ptr(uint32_t block) const {
  if (block >= nblocks_ || !pages_) {
    return nullptr;
  }
  uint32_t page = block / static_cast<uint32_t>(k_blocks_per_page);
  uint32_t index = block % static_cast<uint32_t>(k_blocks_per_page);
  if (page >= npages_ || pages_[page] == nullptr) {
    return nullptr;
  }
  return static_cast<uint8_t*>(pages_[page]) + index * BLOCK_SIZE;
}

void block_begin_io(bool write, uint32_t count) {
  if (count == 0) {
    return;
  }
  size_t bytes = static_cast<size_t>(count) * BLOCK_SIZE;
  for (int i = 0; i < 500; i++) {
    if (CgroupCtl::io_allows(write, bytes)) {
      return;
    }
    scheduler.delay(1);
  }
}

void block_note_io(bool write, uint32_t count) {
  if (count == 0) {
    return;
  }
  CgroupCtl::note_io(write, static_cast<size_t>(count) * BLOCK_SIZE);
}

KStatus BlockDevice::read_sectors(uint32_t sector, uint32_t count, void* out) {
  if (count == 0) {
    return kok();
  }
  if (out == nullptr || sector >= block_count() ||
      count > block_count() - sector) {
    return kerr(KError::Inval);
  }
  block_begin_io(false, count);
  auto* dst = static_cast<uint8_t*>(out);
  for (uint32_t i = 0; i < count; i++) {
    if (auto st = read(sector + i, std::span<uint8_t>{dst + i * BLOCK_SIZE, BLOCK_SIZE});
        !st) {
      return st;
    }
  }
  block_note_io(false, count);
  return kok();
}

KStatus BlockDevice::write_sectors(uint32_t sector, uint32_t count,
                                   const void* in) {
  if (count == 0) {
    return kok();
  }
  if (in == nullptr || sector >= block_count() ||
      count > block_count() - sector) {
    return kerr(KError::Inval);
  }
  block_begin_io(true, count);
  const auto* src = static_cast<const uint8_t*>(in);
  for (uint32_t i = 0; i < count; i++) {
    if (auto st = write(sector + i,
                        std::span<const uint8_t>{src + i * BLOCK_SIZE, BLOCK_SIZE});
        !st) {
      return st;
    }
  }
  block_note_io(true, count);
  return kok();
}

KStatus PartitionView::read(uint32_t block, std::span<uint8_t> out) {
  if (base_ == nullptr || block >= nblocks_) {
    return kerr(KError::Inval);
  }
  return base_->read(start_ + block, out);
}

KStatus PartitionView::write(uint32_t block, std::span<const uint8_t> in) {
  if (base_ == nullptr || block >= nblocks_) {
    return kerr(KError::Inval);
  }
  return base_->write(start_ + block, in);
}

KStatus PartitionView::flush() {
  return base_ != nullptr ? base_->flush() : kerr(KError::Inval);
}

KStatus PartitionView::read_sectors(uint32_t sector, uint32_t count,
                                    void* out) {
  if (base_ == nullptr || sector >= nblocks_ || count > nblocks_ - sector) {
    return kerr(KError::Inval);
  }
  return base_->read_sectors(start_ + sector, count, out);
}

KStatus PartitionView::write_sectors(uint32_t sector, uint32_t count,
                                     const void* in) {
  if (base_ == nullptr || sector >= nblocks_ || count > nblocks_ - sector) {
    return kerr(KError::Inval);
  }
  return base_->write_sectors(start_ + sector, count, in);
}

KStatus RamDisk::read(uint32_t block, std::span<uint8_t> out) {
  if (out.size() != BLOCK_SIZE) {
    return kerr(KError::Inval);
  }
  void* p = block_ptr(block);
  if (p == nullptr) {
    return kerr(KError::Inval);
  }
  block_begin_io(false, 1);
  memcpy(out.data(), p, BLOCK_SIZE);
  block_note_io(false, 1);
  return kok();
}

KStatus RamDisk::write(uint32_t block, std::span<const uint8_t> in) {
  if (in.size() != BLOCK_SIZE) {
    return kerr(KError::Inval);
  }
  void* p = block_ptr(block);
  if (p == nullptr) {
    return kerr(KError::Inval);
  }
  block_begin_io(true, 1);
  memcpy(p, in.data(), BLOCK_SIZE);
  block_note_io(true, 1);
  return kok();
}

KStatus RamDisk::read_sectors(uint32_t sector, uint32_t count, void* out) {
  if (count == 0) {
    return kok();
  }
  if (out == nullptr || sector >= nblocks_ || count > nblocks_ - sector) {
    return kerr(KError::Inval);
  }
  block_begin_io(false, count);
  auto* dst = static_cast<uint8_t*>(out);
  uint32_t cur = sector;
  uint32_t rem = count;
  while (rem > 0) {
    uint32_t index = cur % static_cast<uint32_t>(k_blocks_per_page);
    uint32_t run = static_cast<uint32_t>(k_blocks_per_page) - index;
    if (run > rem) {
      run = rem;
    }
    void* p = block_ptr(cur);
    if (p == nullptr) {
      return kerr(KError::Inval);
    }
    memcpy(dst, p, static_cast<size_t>(run) * BLOCK_SIZE);
    dst += static_cast<size_t>(run) * BLOCK_SIZE;
    cur += run;
    rem -= run;
  }
  block_note_io(false, count);
  return kok();
}

KStatus RamDisk::write_sectors(uint32_t sector, uint32_t count,
                               const void* in) {
  if (count == 0) {
    return kok();
  }
  if (in == nullptr || sector >= nblocks_ || count > nblocks_ - sector) {
    return kerr(KError::Inval);
  }
  block_begin_io(true, count);
  const auto* src = static_cast<const uint8_t*>(in);
  uint32_t cur = sector;
  uint32_t rem = count;
  while (rem > 0) {
    uint32_t index = cur % static_cast<uint32_t>(k_blocks_per_page);
    uint32_t run = static_cast<uint32_t>(k_blocks_per_page) - index;
    if (run > rem) {
      run = rem;
    }
    void* p = block_ptr(cur);
    if (p == nullptr) {
      return kerr(KError::Inval);
    }
    memcpy(p, src, static_cast<size_t>(run) * BLOCK_SIZE);
    src += static_cast<size_t>(run) * BLOCK_SIZE;
    cur += run;
    rem -= run;
  }
  block_note_io(true, count);
  return kok();
}
