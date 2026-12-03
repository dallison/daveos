#pragma once

#include "kresult.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

inline constexpr size_t BLOCK_SIZE = 512;

/* Byte-addressable block store (RAM disk today; virtio-blk later). */
class BlockDevice {
 public:
  virtual ~BlockDevice() = default;

  [[nodiscard]] virtual size_t block_size() const { return BLOCK_SIZE; }
  [[nodiscard]] virtual uint32_t block_count() const = 0;

  [[nodiscard]] virtual KStatus read(uint32_t block,
                                     std::span<uint8_t> out) = 0;
  [[nodiscard]] virtual KStatus write(uint32_t block,
                                      std::span<const uint8_t> in) = 0;
  /* Commit writes the device has already accepted. RAM disks are already
   * durable, so the default succeeds. */
  [[nodiscard]] virtual KStatus flush() { return kok(); }

  /* Contiguous 512-byte sector runs; drivers override for bulk DMA. */
  [[nodiscard]] virtual KStatus read_sectors(uint32_t sector, uint32_t count,
                                             void* out);
  [[nodiscard]] virtual KStatus write_sectors(uint32_t sector, uint32_t count,
                                              const void* in);
};

/* PMM page-backed disk image (not the guest malloc heap). */
class RamDisk : public BlockDevice {
 public:
  [[nodiscard]] static std::unique_ptr<RamDisk> create(uint32_t nblocks);
  ~RamDisk() override;

  [[nodiscard]] uint32_t block_count() const override { return nblocks_; }
  [[nodiscard]] KStatus read(uint32_t block, std::span<uint8_t> out) override;
  [[nodiscard]] KStatus write(uint32_t block,
                              std::span<const uint8_t> in) override;
  [[nodiscard]] KStatus read_sectors(uint32_t sector, uint32_t count,
                                     void* out) override;
  [[nodiscard]] KStatus write_sectors(uint32_t sector, uint32_t count,
                                      const void* in) override;

 private:
  RamDisk() = default;
  [[nodiscard]] void* block_ptr(uint32_t block) const;

  std::unique_ptr<void*[]> pages_;
  uint32_t npages_ = 0;
  uint32_t nblocks_ = 0;
};

