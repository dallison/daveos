#include "block.h"

#include "pmm.h"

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

KStatus RamDisk::read(uint32_t block, std::span<uint8_t> out) {
  if (out.size() != BLOCK_SIZE) {
    return kerr(KError::Inval);
  }
  void* p = block_ptr(block);
  if (p == nullptr) {
    return kerr(KError::Inval);
  }
  memcpy(out.data(), p, BLOCK_SIZE);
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
  memcpy(p, in.data(), BLOCK_SIZE);
  return kok();
}
