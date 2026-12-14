#pragma once

#include "block.h"

#include <memory>

/*
 * BCM2711 EMMC2 SDHCI driver for the Pi 4 SD slot.
 *
 * The controller is 32-bit MMIO only (Linux sdhci_iproc_32only_ops): 8/16-bit
 * register accesses hang the bus. Block size/count and transfer mode/command
 * are written as single 32-bit words. Data uses ADMA2 when the host advertises
 * it and the buffer is DMA-safe; otherwise PIO.
 */
class SdhciDisk : public BlockDevice {
 public:
  [[nodiscard]] static std::unique_ptr<SdhciDisk> probe();

  [[nodiscard]] uint32_t block_count() const override { return nblocks_; }
  [[nodiscard]] KStatus read(uint32_t block, std::span<uint8_t> out) override;
  [[nodiscard]] KStatus write(uint32_t block,
                              std::span<const uint8_t> in) override;
  [[nodiscard]] KStatus read_sectors(uint32_t sector, uint32_t count,
                                     void* out) override;
  [[nodiscard]] KStatus write_sectors(uint32_t sector, uint32_t count,
                                      const void* in) override;

 private:
  SdhciDisk() = default;

  [[nodiscard]] uint32_t read32(uint32_t off) const;
  void write32(uint32_t off, uint32_t val);
  [[nodiscard]] uint16_t read16(uint32_t off) const;
  void write16(uint32_t off, uint16_t val);
  [[nodiscard]] uint8_t read8(uint32_t off) const;
  void write8(uint32_t off, uint8_t val);
  void wr_delay();

  [[nodiscard]] KStatus soft_reset(uint8_t mask);
  [[nodiscard]] KStatus set_clock(uint32_t hz);
  [[nodiscard]] KStatus wait_inhibit();
  [[nodiscard]] KStatus send_cmd(uint32_t cmd, uint32_t arg, uint32_t* resp,
                                 bool data);
  [[nodiscard]] KStatus transfer_pio(bool write, uint32_t blocks,
                                     uint8_t* buf);
  /* Program ADMA/SDMA addresses before the data command. */
  [[nodiscard]] KStatus prepare_dma(bool write, uint32_t blocks, uint8_t* buf);
  /* Wait for DMA completion after the data command response. */
  [[nodiscard]] KStatus finish_dma(bool write, uint32_t blocks, uint8_t* buf);
  [[nodiscard]] KStatus transfer_data(bool write, uint32_t blocks,
                                      uint8_t* buf);
  [[nodiscard]] bool use_dma(const uint8_t* buf, uint32_t blocks) const;
  [[nodiscard]] uint32_t dma_bus_addr(uintptr_t cpu_pa) const;
  void sync_dma_buffer(uint8_t* buf, uint32_t bytes, bool write);
  [[nodiscard]] KStatus set_bus_mode();
  /* Pick phys vs 0xc0000000 alias by reading MBR over DMA; else PIO. */
  void probe_dma();
  [[nodiscard]] KStatus init_card();
  /* U-Boot left the card in transfer state; try CMD17 without re-init. */
  [[nodiscard]] bool try_adopt_uboot();
  [[nodiscard]] const char* dma_name() const;

  uintptr_t base_ = 0;
  uint32_t nblocks_ = 0;
  uint32_t rca_ = 0;
  uint32_t clock_hz_ = 400000;
  /* OR'd into CPU PA for EMMC2 DMA; 0 = identity, 0xc0000000 = legacy alias. */
  uint32_t dma_alias_ = 0;
  uint16_t xfer_mode_ = 0;
  uint8_t* adma_desc_ = nullptr;
  bool sdhc_ = false;
  bool ready_ = false;
  bool adma_ = false;
  bool sdma_ = false;
  bool bus4_ = false;
};
