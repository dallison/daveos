#pragma once

#include "block.h"

#include <cstdint>
#include <memory>

/*
 * Minimal virtio-mmio block driver (modern / version 2), polling used ring.
 * Returns null when no virtio-blk device is present.
 */
class VirtioBlk : public BlockDevice {
 public:
  [[nodiscard]] static std::unique_ptr<VirtioBlk> probe();
  ~VirtioBlk() override;

  [[nodiscard]] uint32_t block_count() const override { return nblocks_; }
  [[nodiscard]] KStatus read(uint32_t block, std::span<uint8_t> out) override;
  [[nodiscard]] KStatus write(uint32_t block,
                              std::span<const uint8_t> in) override;
  [[nodiscard]] KStatus read_sectors(uint32_t sector, uint32_t count,
                                     void* out) override;
  [[nodiscard]] KStatus write_sectors(uint32_t sector, uint32_t count,
                                      const void* in) override;

 private:
  VirtioBlk() = default;
  [[nodiscard]] KStatus init(uintptr_t mmio_va);
  [[nodiscard]] KStatus xfer(uint32_t sector, void* buf, bool write);
  [[nodiscard]] KStatus xfer_phys(uint32_t sector, uintptr_t phys_addr,
                                  uint32_t byte_len, bool write);

  volatile uint32_t* mmio_ = nullptr;
  void* queue_page_ = nullptr;
  void* data_page_ = nullptr;
  uint32_t nblocks_ = 0;
  uint16_t queue_size_ = 0;
  uint16_t next_avail_ = 0;
};

