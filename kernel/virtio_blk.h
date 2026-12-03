#pragma once

#include "block.h"
#include "mutex.h"

#include <cstdint>
#include <memory>

/*
 * Virtio-mmio block driver (modern / version 2).
 *
 * Completion blocks the requesting thread (dropping the kernel lock) until
 * handle_irq wakes it; before the scheduler runs, it WFI-polls used.idx.
 * UAccess PA→KVA / copyout_process keeps foreign-AS copies safe
 * across preemption (the old USER_AUX_PHDR SYNC during mid-I/O yield).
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
  [[nodiscard]] KStatus flush() override;

  void handle_irq();

 private:
  VirtioBlk() = default;
  [[nodiscard]] KStatus init(uintptr_t mmio_va, uint32_t slot);
  [[nodiscard]] KStatus xfer(uint32_t sector, void* buf, bool write);
  [[nodiscard]] KStatus xfer_phys(uint32_t sector, uintptr_t phys_addr,
                                  uint32_t byte_len, bool write);
  [[nodiscard]] KStatus xfer_phys_locked(uint32_t sector, uintptr_t phys_addr,
                                         uint32_t byte_len, bool write);
  [[nodiscard]] KStatus flush_locked();
  void wait_completion(uint16_t last_used);

  volatile uint32_t* mmio_ = nullptr;
  void* queue_page_ = nullptr;
  void* data_page_ = nullptr;
  uint32_t nblocks_ = 0;
  uint16_t queue_size_ = 0;
  uint16_t next_avail_ = 0;
  uint32_t irq_ = 0;
  bool irq_registered_ = false;
  bool flush_ok_ = false;
  /* Thread blocked in wait_completion(). Read and written with the kernel
   * lock held: the waiter sets it, and handle_irq runs under irq_entry. */
  struct Thread* waiter_ = nullptr;
  Mutex lock_{};
};
