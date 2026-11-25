#ifndef DAVEOS_VIRTIO_BLK_H_
#define DAVEOS_VIRTIO_BLK_H_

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

 private:
  VirtioBlk() = default;
  [[nodiscard]] KStatus init(uintptr_t mmio_va);
  [[nodiscard]] KStatus xfer(uint32_t sector, void* buf, bool write);

  volatile uint32_t* mmio_ = nullptr;
  void* queue_page_ = nullptr;
  void* data_page_ = nullptr;
  uint32_t nblocks_ = 0;
  uint16_t queue_size_ = 0;
  uint16_t next_avail_ = 0;
};

#endif /* DAVEOS_VIRTIO_BLK_H_ */
