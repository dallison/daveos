#ifndef DAVEOS_BLOCK_H_
#define DAVEOS_BLOCK_H_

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

 private:
  RamDisk() = default;
  [[nodiscard]] void* block_ptr(uint32_t block) const;

  std::unique_ptr<void*[]> pages_;
  uint32_t npages_ = 0;
  uint32_t nblocks_ = 0;
};

#endif /* DAVEOS_BLOCK_H_ */
