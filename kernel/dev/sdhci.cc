#include "sdhci.h"

#include "block.h"
#include "board.h"
#include "cpu.h"
#include "irqsave.h"
#include "pmm.h"
#include "timer.h"
#include "safety.h"

#include <new>
#include <stdio.h>
#include <string.h>

#if defined(DAVEOS_BOARD_RPI4)

namespace {

constexpr uint32_t kSdmaAddr = 0x00;
constexpr uint32_t kBlkSize = 0x04;   /* + Block Count at +2; write as word */
constexpr uint32_t kArg = 0x08;
constexpr uint32_t kXferMode = 0x0c;  /* + Command at +2; write as word */
constexpr uint32_t kResp0 = 0x10;
constexpr uint32_t kBufData = 0x20;
constexpr uint32_t kPresent = 0x24;
constexpr uint32_t kHostCtrl = 0x28;
constexpr uint32_t kPower = 0x29;
constexpr uint32_t kClock = 0x2c;
constexpr uint32_t kTimeout = 0x2e;
constexpr uint32_t kSwReset = 0x2f;
constexpr uint32_t kIntStat = 0x30;
constexpr uint32_t kIntEnable = 0x34;
constexpr uint32_t kSigEnable = 0x38;
constexpr uint32_t kCaps = 0x40;
constexpr uint32_t kAdmaAddr = 0x58;

constexpr uint32_t kPresentCmdInhibit = 1u << 0;
constexpr uint32_t kPresentDatInhibit = 1u << 1;
constexpr uint32_t kPresentBufRead = 1u << 11;
constexpr uint32_t kPresentBufWrite = 1u << 10;

constexpr uint8_t kPowerOn = 0x01;
constexpr uint8_t kPower330 = 0x0e;

constexpr uint8_t kHostCtrl4Bit = 1u << 1;
constexpr uint8_t kHostCtrlHispeed = 1u << 2;
constexpr uint8_t kHostCtrlDmaSdma = 0u << 3;
constexpr uint8_t kHostCtrlDmaAdma2 = 2u << 3;
constexpr uint8_t kHostCtrlDmaMask = 3u << 3;

constexpr uint16_t kClockIntEn = 1u << 0;
constexpr uint16_t kClockStable = 1u << 1;
constexpr uint16_t kClockCardEn = 1u << 2;

constexpr uint8_t kResetAll = 1u << 0;
constexpr uint8_t kResetCmd = 1u << 1;
constexpr uint8_t kResetDat = 1u << 2;

constexpr uint32_t kIntCmd = 1u << 0;
constexpr uint32_t kIntXfer = 1u << 1;
constexpr uint32_t kIntDma = 1u << 3;
constexpr uint32_t kIntBufWrite = 1u << 4;
constexpr uint32_t kIntBufRead = 1u << 5;
constexpr uint32_t kIntError = 1u << 15;
constexpr uint32_t kIntAdmaError = 1u << 25;

constexpr uint16_t kCmdRespNone = 0;
constexpr uint16_t kCmdResp136 = 1u << 0;
constexpr uint16_t kCmdResp48 = 2u << 0;
constexpr uint16_t kCmdResp48b = 3u << 0;
constexpr uint16_t kCmdCrc = 1u << 3;
constexpr uint16_t kCmdIndex = 1u << 4;
constexpr uint16_t kCmdData = 1u << 5;

constexpr uint16_t kXferDmaEn = 1u << 0;
constexpr uint16_t kXferBlkCountEn = 1u << 1;
constexpr uint16_t kXferAutoCmd12 = 1u << 2;
constexpr uint16_t kXferRead = 1u << 4;
constexpr uint16_t kXferMulti = 1u << 5;

constexpr uint32_t kCapsAdma2 = 1u << 19;
constexpr uint32_t kCapsSdma = 1u << 22;

/* Caps base-clock field is broken on BCM2711; firmware feeds ~100 MHz. */
constexpr uint32_t kBaseClockHz = 100000000u;

/* ADMA2 32-bit descriptor: VALID|END|TRAN + length + physical address. */
constexpr uint16_t kAdmaValid = 1u << 0;
constexpr uint16_t kAdmaEnd = 1u << 1;
constexpr uint16_t kAdmaTran = 2u << 4;
constexpr size_t kAdmaDescBytes = 8;
constexpr size_t kCacheLine = 64;

void delay_us(uint32_t us) {
  const uint64_t ticks = (timer.freq() * us + 999999u) / 1000000u;
  const uint64_t start = timer.count();
  while (timer.count() - start < ticks) {
  }
}

}  // namespace

uint32_t SdhciDisk::read32(uint32_t off) const {
  return *reinterpret_cast<volatile uint32_t*>(base_ + off);
}

void SdhciDisk::write32(uint32_t off, uint32_t val) {
  *reinterpret_cast<volatile uint32_t*>(base_ + off) = val;
  if (off != kBufData) {
    wr_delay();
  }
}

uint16_t SdhciDisk::read16(uint32_t off) const {
  uint32_t word = read32(off & ~3u);
  return static_cast<uint16_t>(word >> ((off & 2u) * 8u));
}

void SdhciDisk::write16(uint32_t off, uint16_t val) {
  uint32_t aligned = off & ~3u;
  uint32_t shift = (off & 2u) * 8u;
  uint32_t word = read32(aligned);
  word = (word & ~(uint32_t{0xffffu} << shift)) |
         (static_cast<uint32_t>(val) << shift);
  write32(aligned, word);
}

uint8_t SdhciDisk::read8(uint32_t off) const {
  uint32_t word = read32(off & ~3u);
  return static_cast<uint8_t>(word >> ((off & 3u) * 8u));
}

void SdhciDisk::write8(uint32_t off, uint8_t val) {
  uint32_t aligned = off & ~3u;
  uint32_t shift = (off & 3u) * 8u;
  uint32_t word = read32(aligned);
  word = (word & ~(uint32_t{0xffu} << shift)) |
         (static_cast<uint32_t>(val) << shift);
  write32(aligned, word);
}

void SdhciDisk::wr_delay() {
  /* Allow two SD clocks between non-data writes. */
  delay_us(ready_ ? 1 : 6);
}

KStatus SdhciDisk::soft_reset(uint8_t mask) {
  write8(kSwReset, mask);
  for (int i = 0; i < 20000; i++) {
    if ((read8(kSwReset) & mask) == 0) {
      return kok();
    }
    delay_us(5);
  }
  return kerr(KError::Fault);
}

KStatus SdhciDisk::set_clock(uint32_t hz) {
  write16(kClock, 0);
  /* SDHCI v3 encodes half the divisor. 100 MHz / (2 * 1) = 50 MHz. */
  uint32_t div = 1;
  if (hz < kBaseClockHz) {
    div = (kBaseClockHz + 2u * hz - 1u) / (2u * hz);
    if (div == 0) {
      div = 1;
    }
  } else {
    div = 0; /* base clock as card clock when requested rate >= base */
  }
  uint16_t clk = static_cast<uint16_t>(((div & 0xffu) << 8) |
                                       (((div >> 8) & 3u) << 6) | kClockIntEn);
  write16(kClock, clk);
  for (int i = 0; i < 20000; i++) {
    if ((read16(kClock) & kClockStable) != 0) {
      write16(kClock, static_cast<uint16_t>(clk | kClockCardEn));
      clock_hz_ = hz;
      return kok();
    }
    delay_us(5);
  }
  return kerr(KError::Fault);
}

KStatus SdhciDisk::wait_inhibit() {
  for (int i = 0; i < 20000; i++) {
    uint32_t st = read32(kPresent);
    if ((st & (kPresentCmdInhibit | kPresentDatInhibit)) == 0) {
      return kok();
    }
    delay_us(5);
  }
  return kerr(KError::Fault);
}

KStatus SdhciDisk::send_cmd(uint32_t cmd_idx, uint32_t arg, uint32_t* resp,
                            bool data) {
  if (auto st = wait_inhibit(); !st) {
    return st;
  }
  write32(kIntStat, 0xffffffffu);
  write32(kArg, arg);
  uint16_t flags = kCmdCrc | kCmdIndex;
  if (cmd_idx == 0) {
    flags = kCmdRespNone;
  } else if (cmd_idx == 41) {
    flags = kCmdResp48; /* R3 carries neither a CRC nor a command index. */
  } else if (cmd_idx == 2 || cmd_idx == 9) {
    flags = kCmdResp136 | kCmdCrc;
  } else if (cmd_idx == 7 || cmd_idx == 12) {
    flags = kCmdResp48b | kCmdCrc | kCmdIndex;
  } else {
    flags = kCmdResp48 | kCmdCrc | kCmdIndex;
  }
  if (data) {
    flags = static_cast<uint16_t>(flags | kCmdData);
  } else {
    xfer_mode_ = 0;
  }
  uint16_t cmd = static_cast<uint16_t>((cmd_idx << 8) | flags);
  /* Transfer mode (lo) + command (hi) must be one 32-bit store. */
  write32(kXferMode, static_cast<uint32_t>(xfer_mode_) |
                          (static_cast<uint32_t>(cmd) << 16));

  for (int i = 0; i < 50000; i++) {
    uint32_t st = read32(kIntStat);
    if ((st & kIntError) != 0) {
      write32(kIntStat, st);
      return kerr(KError::Fault);
    }
    if ((st & kIntCmd) != 0) {
      write32(kIntStat, kIntCmd);
      if (resp != nullptr) {
        resp[0] = read32(kResp0);
        if (cmd_idx == 2 || cmd_idx == 9) {
          resp[1] = read32(kResp0 + 4);
          resp[2] = read32(kResp0 + 8);
          resp[3] = read32(kResp0 + 12);
        }
      }
      return kok();
    }
    delay_us(2);
  }
  return kerr(KError::Fault);
}

KStatus SdhciDisk::transfer_pio(bool write, uint32_t blocks, uint8_t* buf) {
  const uint32_t event = write ? kIntBufWrite : kIntBufRead;
  for (uint32_t b = 0; b < blocks; b++) {
    for (int i = 0; i < 50000; i++) {
      uint32_t st = read32(kIntStat);
      if ((st & kIntError) != 0) {
        write32(kIntStat, st);
        return kerr(KError::Fault);
      }
      uint32_t present = read32(kPresent);
      bool ready = write ? (present & kPresentBufWrite) != 0
                         : (present & kPresentBufRead) != 0;
      if (ready && (st & event) != 0) {
        /* Buffer-ready is latched per block; acknowledge before draining. */
        write32(kIntStat, event);
        break;
      }
      delay_us(2);
      if (i == 49999) {
        return kerr(KError::Fault);
      }
    }
    uint32_t* words = reinterpret_cast<uint32_t*>(buf + b * BLOCK_SIZE);
    for (uint32_t w = 0; w < BLOCK_SIZE / 4; w++) {
      if (write) {
        write32(kBufData, words[w]);
      } else {
        words[w] = read32(kBufData);
      }
    }
  }
  for (int i = 0; i < 50000; i++) {
    uint32_t st = read32(kIntStat);
    if ((st & kIntError) != 0) {
      write32(kIntStat, st);
      return kerr(KError::Fault);
    }
    if ((st & kIntXfer) != 0) {
      write32(kIntStat, kIntXfer);
      return kok();
    }
    delay_us(10);
  }
  return kerr(KError::Fault);
}

void SdhciDisk::sync_dma_buffer(uint8_t* buf, uint32_t bytes, bool write) {
  uintptr_t va = reinterpret_cast<uintptr_t>(buf);
  if (write) {
    cpu_dcache_clean_range(va, bytes);
  } else {
    cpu_dcache_invalidate_range(va, bytes);
  }
  cpu_dma_barrier();
}

const char* SdhciDisk::dma_name() const {
  if (adma_) {
    return "adma2";
  }
  if (sdma_) {
    return "sdma";
  }
  return "pio";
}

/* EMMC2 DMA window: first 1 GiB of CPU physical RAM only. */
constexpr uint64_t kDmaPaLimit = UINT64_C(0x40000000);

uint32_t SdhciDisk::dma_bus_addr(uintptr_t cpu_pa) const {
  /* Firmware may identity-map or alias at 0xc0000000; probe_dma() sets
   * dma_alias_. */
  if (cpu_pa >= kDmaPaLimit) {
    return 0;
  }
  return static_cast<uint32_t>(cpu_pa) | dma_alias_;
}

bool SdhciDisk::use_dma(const uint8_t* buf, uint32_t blocks) const {
  if ((!adma_ && !sdma_) || buf == nullptr || blocks == 0) {
    return false;
  }
  if (adma_ && adma_desc_ == nullptr) {
    return false;
  }
  uintptr_t va = reinterpret_cast<uintptr_t>(buf);
  /* Cache-line align so clean/invalidate cannot touch neighbors. */
  if ((va & (kCacheLine - 1u)) != 0) {
    return false;
  }
  const uint64_t bytes = static_cast<uint64_t>(blocks) * BLOCK_SIZE;
  /* One 4 KiB desc page holds 512 ADMA2 entries; each carries ≤65535 bytes. */
  constexpr uint64_t kMaxAdmaBytes =
      static_cast<uint64_t>(PAGE_SIZE / kAdmaDescBytes) * 65535u;
  if (bytes == 0 || bytes > kMaxAdmaBytes) {
    return false;
  }
  /* SDMA is single-shot; keep it under one length field. */
  if (!adma_ && bytes > 65535u) {
    return false;
  }
  uintptr_t pa = virt_to_phys(va);
  /* Whole buffer must sit in the EMMC2 window — a transfer that starts
   * below 1 GiB and extends past it corrupts RAM (seen as EL1 fetch at 0). */
  if (dma_bus_addr(pa) == 0 || pa + bytes > kDmaPaLimit) {
    return false;
  }
  if (adma_ && dma_bus_addr(virt_to_phys(
                   reinterpret_cast<uintptr_t>(adma_desc_))) == 0) {
    return false;
  }
  return true;
}

void SdhciDisk::probe_dma() {
  adma_ = false;
  sdma_ = false;
  if (kSafetyBuild) {
    printf("sdhci: DMA disabled on the safety overlay\n");
    return;
  }
  if (adma_desc_ == nullptr) {
    printf("sdhci: DMA probe skipped (no descriptor page)\n");
    return;
  }
  uint32_t caps = read32(kCaps);
  const bool want_adma = (caps & kCapsAdma2) != 0;
  const bool want_sdma = (caps & kCapsSdma) != 0;
  if (!want_adma && !want_sdma) {
    printf("sdhci: DMA not advertised in caps=%x\n", caps);
    return;
  }

  /* 64 KiB multi-block probe covers ext4/elf bulk bounce + ADMA chaining. */
  constexpr uint32_t kProbeBlocks = 128;
  constexpr size_t kProbePages = (kProbeBlocks * BLOCK_SIZE) / PAGE_SIZE;
  auto pages = pmm.alloc_contiguous_below(kProbePages, kDmaPaLimit,
                                          PageUse::Dma);
  auto ref_pages = pmm.alloc_contiguous_below(kProbePages, kDmaPaLimit,
                                              PageUse::Dma);
  if (!pages || !ref_pages) {
    if (pages) {
      auto* p = static_cast<uint8_t*>(*pages);
      for (size_t i = 0; i < kProbePages; ++i) {
        pmm.free(p + i * PAGE_SIZE);
      }
    }
    if (ref_pages) {
      auto* p = static_cast<uint8_t*>(*ref_pages);
      for (size_t i = 0; i < kProbePages; ++i) {
        pmm.free(p + i * PAGE_SIZE);
      }
    }
    printf("sdhci: DMA probe skipped (no bounce)\n");
    return;
  }
  auto* buf = static_cast<uint8_t*>(*pages);
  auto* ref = static_cast<uint8_t*>(*ref_pages);
  adma_ = false;
  sdma_ = false;
  if (auto st = read_sectors(0, kProbeBlocks, ref); !st || ref[510] != 0x55 ||
                                                     ref[511] != 0xaa) {
    printf("sdhci: DMA probe: PIO multi-block read failed\n");
    for (size_t i = 0; i < kProbePages; ++i) {
      pmm.free(buf + i * PAGE_SIZE);
      pmm.free(ref + i * PAGE_SIZE);
    }
    return;
  }

  auto free_bounces = [&]() {
    for (size_t i = 0; i < kProbePages; ++i) {
      pmm.free(buf + i * PAGE_SIZE);
      pmm.free(ref + i * PAGE_SIZE);
    }
  };

  const uint32_t aliases[] = {0u, 0xc0000000u};
  for (uint32_t alias : aliases) {
    dma_alias_ = alias;
    adma_ = want_adma;
    sdma_ = !adma_ && want_sdma;
    /* SDMA cannot express 65536 bytes in one shot. */
    const uint32_t blocks = adma_ ? kProbeBlocks : 127u;
    uint8_t host = static_cast<uint8_t>(kHostCtrl4Bit | kHostCtrlHispeed);
    host = static_cast<uint8_t>(host & static_cast<uint8_t>(~kHostCtrlDmaMask));
    if (adma_) {
      host = static_cast<uint8_t>(host | kHostCtrlDmaAdma2);
    }
    write8(kHostCtrl, host);

    /* DMA-only multi-block: exercises descriptor chaining for 64 KiB. */
    memset(buf, 0, blocks * BLOCK_SIZE);
    write32(kBlkSize, BLOCK_SIZE | (7u << 12) | (blocks << 16));
    xfer_mode_ = static_cast<uint16_t>(kXferDmaEn | kXferBlkCountEn |
                                       kXferRead | kXferMulti | kXferAutoCmd12);
    uint32_t data_pa = static_cast<uint32_t>(
        virt_to_phys(reinterpret_cast<uintptr_t>(buf)));
    uint32_t data_bus = dma_bus_addr(data_pa);
    printf("sdhci: DMA try alias=%#x mode=%s pa=%#x bus=%#x blocks=%u\n",
           alias, dma_name(), data_pa, data_bus, blocks);

    uint32_t resp[4]{};
    bool ok = false;
    if (auto st = prepare_dma(false, blocks, buf); st) {
      if (auto st2 = send_cmd(18, 0, resp, true); st2) {
        if (auto st3 = finish_dma(false, blocks, buf); st3) {
          ok = memcmp(buf, ref, blocks * BLOCK_SIZE) == 0;
        } else {
          printf("sdhci: DMA finish err int=%x\n", read32(kIntStat));
        }
      } else {
        printf("sdhci: DMA CMD18 err int=%x\n", read32(kIntStat));
      }
    } else {
      printf("sdhci: DMA prepare failed\n");
    }
    if (ok) {
      printf("sdhci: DMA ok alias=%#x mode=%s (max %u sectors)\n", alias,
             dma_name(), 128u);
      free_bounces();
      return;
    }
    printf("sdhci: DMA alias=%#x failed; trying next\n", alias);
    (void)send_cmd(12, 0, resp, false);
    (void)soft_reset(kResetDat);
    adma_ = false;
    sdma_ = false;
  }
  dma_alias_ = 0;
  write8(kHostCtrl, static_cast<uint8_t>(kHostCtrl4Bit | kHostCtrlHispeed));
  free_bounces();
  printf("sdhci: DMA self-test failed; staying on PIO\n");
}

KStatus SdhciDisk::prepare_dma(bool write, uint32_t blocks, uint8_t* buf) {
  const uint32_t bytes = blocks * BLOCK_SIZE;
  uint32_t data_bus =
      dma_bus_addr(virt_to_phys(reinterpret_cast<uintptr_t>(buf)));
  if (data_bus == 0) {
    return kerr(KError::Inval);
  }
  if (write) {
    sync_dma_buffer(buf, bytes, true);
  } else {
    sync_dma_buffer(buf, bytes, false);
  }
  if (adma_) {
    uint32_t desc_bus =
        dma_bus_addr(virt_to_phys(reinterpret_cast<uintptr_t>(adma_desc_)));
    if (desc_bus == 0) {
      return kerr(KError::Inval);
    }
    /* Chain descriptors for >65535-byte transfers. Each segment must be a
     * multiple of BLOCK_SIZE so data addresses stay word-aligned — a
     * 65535+1 split misaligned the second pointer and corrupted RAM. */
    uint32_t off = 0;
    uint32_t left = bytes;
    size_t di = 0;
    constexpr size_t kMaxDesc = PAGE_SIZE / kAdmaDescBytes;
    while (left > 0) {
      if (di >= kMaxDesc) {
        return kerr(KError::Inval);
      }
      uint32_t chunk = left > 65535u ? 65535u : left;
      chunk -= chunk % BLOCK_SIZE;
      if (chunk == 0) {
        return kerr(KError::Inval);
      }
      bool last = chunk == left;
      uint16_t* d16 =
          reinterpret_cast<uint16_t*>(adma_desc_ + di * kAdmaDescBytes);
      uint32_t* d32 =
          reinterpret_cast<uint32_t*>(adma_desc_ + di * kAdmaDescBytes);
      uint16_t attr = static_cast<uint16_t>(kAdmaValid | kAdmaTran);
      if (last) {
        attr = static_cast<uint16_t>(attr | kAdmaEnd);
      }
      d16[0] = attr;
      d16[1] = static_cast<uint16_t>(chunk);
      d32[1] = data_bus + off;
      off += chunk;
      left -= chunk;
      ++di;
    }
    sync_dma_buffer(adma_desc_, di * kAdmaDescBytes, true);
    write32(kSdmaAddr, 0);
    write32(kAdmaAddr, desc_bus);
  } else {
    write32(kSdmaAddr, data_bus);
  }
  return kok();
}

KStatus SdhciDisk::finish_dma(bool write, uint32_t blocks, uint8_t* buf) {
  const uint32_t bytes = blocks * BLOCK_SIZE;
  /* Keep 2 µs between status polls — tight-poll (with or without a
   * post-completion settle) brings back ld.so SIGILL at 0x2180. */
  for (int i = 0; i < 200000; i++) {
    uint32_t st = read32(kIntStat);
    if ((st & (kIntError | kIntAdmaError)) != 0) {
      write32(kIntStat, st);
      return kerr(KError::Fault);
    }
    if ((st & kIntDma) != 0) {
      write32(kIntStat, kIntDma);
      if (sdma_ && !adma_) {
        /* SDMA boundary hit: reload the next physical address. */
        write32(kSdmaAddr, read32(kSdmaAddr));
      }
    }
    if ((st & kIntXfer) != 0) {
      write32(kIntStat, kIntXfer);
      if (!write) {
        sync_dma_buffer(buf, bytes, false);
      }
      return kok();
    }
    delay_us(2);
  }
  return kerr(KError::Fault);
}

KStatus SdhciDisk::transfer_data(bool write, uint32_t blocks, uint8_t* buf) {
  /* DMA vs PIO is chosen before the command (xfer_mode_ DMA bit). Falling
   * back mid-transfer is impossible; the caller must re-issue without DMA.
   * prepare_dma() must already have run before send_cmd. */
  if ((xfer_mode_ & kXferDmaEn) != 0) {
    return finish_dma(write, blocks, buf);
  }
  return transfer_pio(write, blocks, buf);
}

KStatus SdhciDisk::set_bus_mode() {
  uint32_t resp[4]{};
  if (auto st = send_cmd(55, rca_, resp, false); !st) {
    printf("sdhci: CMD55 for bus width failed\n");
    return st;
  }
  if (auto st = send_cmd(6, 2, resp, false); !st) { /* ACMD6: 4-bit */
    printf("sdhci: ACMD6 failed\n");
    return st;
  }
  /* 4-bit + High Speed. DMA stays off until proven separately. */
  uint8_t host = static_cast<uint8_t>(kHostCtrl4Bit | kHostCtrlHispeed);
  host = static_cast<uint8_t>(host & static_cast<uint8_t>(~kHostCtrlDmaMask));
  if (adma_) {
    host = static_cast<uint8_t>(host | kHostCtrlDmaAdma2);
  } else if (sdma_) {
    host = static_cast<uint8_t>(host | kHostCtrlDmaSdma);
  }
  write8(kHostCtrl, host);
  bus4_ = true;
  if (auto st = set_clock(50000000); !st) {
    printf("sdhci: clock 50M failed; staying at 25M\n");
    write8(kHostCtrl, kHostCtrl4Bit);
    if (auto st25 = set_clock(25000000); !st25) {
      return st25;
    }
  }
  return kok();
}

KStatus SdhciDisk::init_card() {
  printf("sdhci: init\n");
  if (auto st = soft_reset(kResetCmd); !st) {
    printf("sdhci: CMD reset failed\n");
    return st;
  }
  if (auto st = soft_reset(kResetDat); !st) {
    printf("sdhci: DAT reset failed\n");
    return st;
  }
  /* Never write power=0 on BCM2711 (NO_PWR0); leave bus powered at 3.3 V. */
  write8(kPower, static_cast<uint8_t>(kPowerOn | kPower330));
  delay_us(1000);
  write8(kTimeout, 0x0e);
  write8(kHostCtrl, 0); /* 1-bit until after select */
  write32(kIntEnable, 0xffffffffu);
  write32(kSigEnable, 0);
  (void)read32(kCaps);
  /* Capabilities are applied in probe_dma() after the bus is up. */
  adma_ = false;
  sdma_ = false;
  if (auto st = set_clock(400000); !st) {
    printf("sdhci: clock 400k failed\n");
    return st;
  }
  delay_us(1000);

  /* DT broken-cd: Present.CardInserted is unreliable; probe the card. */

  if (auto st = send_cmd(0, 0, nullptr, false); !st) {
    printf("sdhci: CMD0 failed\n");
    return st;
  }
  delay_us(1000);

  uint32_t resp[4]{};
  (void)send_cmd(8, 0x1aa, resp, false); /* voltage check; may fail on old cards */

  bool ocr_ready = false;
  for (int i = 0; i < 200; i++) {
    if (auto st = send_cmd(55, 0, resp, false); !st) {
      printf("sdhci: CMD55 failed\n");
      return st;
    }
    uint32_t arg = 0x00ff8000u | (1u << 30); /* HCS */
    if (auto st = send_cmd(41, arg, resp, false); !st) {
      printf("sdhci: ACMD41 failed\n");
      return st;
    }
    if ((resp[0] & (1u << 31)) != 0) {
      ocr_ready = true;
      sdhc_ = (resp[0] & (1u << 30)) != 0;
      break;
    }
    delay_us(5000);
  }
  if (!ocr_ready) {
    printf("sdhci: card did not become ready\n");
    return kerr(KError::Fault);
  }

  if (auto st = send_cmd(2, 0, resp, false); !st) {
    printf("sdhci: CMD2 failed\n");
    return st;
  }
  if (auto st = send_cmd(3, 0, resp, false); !st) {
    printf("sdhci: CMD3 failed\n");
    return st;
  }
  rca_ = resp[0] & 0xffff0000u;
  if (auto st = send_cmd(9, rca_, resp, false); !st) {
    printf("sdhci: CMD9 failed\n");
    return st;
  }
  /* SDHCI strips the low CRC/end byte of an R2 response. RESP0 holds
   * CSD[39:8], RESP1 holds [71:40] and RESP2 holds [103:72]. */
  uint64_t blocks;
  if (sdhc_) {
    uint32_t csize = (resp[1] >> 8) & 0x3fffffu; /* [69:48] */
    blocks = (csize + 1ull) * 1024u;
  } else {
    uint32_t csize = ((resp[2] & 3u) << 10) | (resp[1] >> 22);
    uint32_t mult = 1u << (((resp[1] >> 7) & 7u) + 2u);
    uint32_t bl_len = 1u << ((resp[2] >> 8) & 0xfu);
    blocks = (csize + 1ull) * mult * bl_len / BLOCK_SIZE;
  }
  if (blocks == 0 || blocks > UINT32_MAX) {
    return kerr(KError::Inval);
  }
  nblocks_ = static_cast<uint32_t>(blocks);

  if (auto st = send_cmd(7, rca_, resp, false); !st) {
    printf("sdhci: CMD7 failed\n");
    return st;
  }
  if (!sdhc_) {
    if (auto st = send_cmd(16, BLOCK_SIZE, resp, false); !st) {
      printf("sdhci: CMD16 failed\n");
      return st;
    }
  }
  if (auto st = wait_inhibit(); !st) {
    printf("sdhci: card still busy\n");
    return st;
  }
  /* Move to 25 MHz before 4-bit/HS so ACMD6 is not on the 400 kHz bus. */
  if (auto st = set_clock(25000000); !st) {
    printf("sdhci: clock 25M failed\n");
    return st;
  }
  if (auto st = set_bus_mode(); !st) {
    return st;
  }
  ready_ = true;
  probe_dma();
  printf("sdhci: ready blocks=%u sdhc=%d rca=%#x bus=%ubit hz=%u dma=%s\n",
         nblocks_, sdhc_ ? 1 : 0, rca_, bus4_ ? 4u : 1u, clock_hz_,
         dma_name());
  return kok();
}

bool SdhciDisk::try_adopt_uboot() {
  /* U-Boot may have left the card in transfer state after fatload. */
  uint32_t present = read32(kPresent);
  uint32_t clock = read32(kClock);
  uint32_t caps = read32(kCaps);
  printf("sdhci: adopt present=%x clock=%x caps=%x\n", present, clock, caps);
  if ((clock & kClockCardEn) == 0) {
    return false;
  }

  write32(kIntEnable, 0xffffffffu);
  write32(kSigEnable, 0);
  write32(kIntStat, 0xffffffffu);
  adma_ = false;
  sdma_ = false;

  /* Assume SDHC block addressing and a large enough capacity for MBR+root. */
  sdhc_ = true;
  nblocks_ = 1u << 26; /* 32 GiB worth of 512-byte blocks */
  ready_ = true;
  /* RCA unknown after adopt; bus-width ACMD6 needs it. Re-query with CMD3
   * is unsafe while selected — keep PIO at whatever U-Boot left until a
   * full init. Prefer upgrading when CMD13/RCA is available via full init. */
  bus4_ = false;
  clock_hz_ = 25000000;

  uint8_t mbr[BLOCK_SIZE]{};
  if (auto st = read_sectors(0, 1, mbr); !st) {
    printf("sdhci: adopt read failed\n");
    ready_ = false;
    return false;
  }
  if (mbr[510] != 0x55 || mbr[511] != 0xaa) {
    printf("sdhci: adopt bad MBR sig %x %x\n", mbr[510], mbr[511]);
    ready_ = false;
    return false;
  }
  /* Force a clean init so 4-bit / 50 MHz / ADMA apply; adopt only probed
   * that the controller was live. */
  ready_ = false;
  printf("sdhci: U-Boot left a live card; continuing with full init\n");
  return false;
}

std::unique_ptr<SdhciDisk> SdhciDisk::probe() {
  printf("sdhci: probe\n");
  auto disk = std::unique_ptr<SdhciDisk>(new (std::nothrow) SdhciDisk());
  if (!disk) {
    return nullptr;
  }
  disk->base_ = BOARD_SDHCI_BASE;
  if (auto desc = pmm.alloc_below(kDmaPaLimit); desc) {
    disk->adma_desc_ = static_cast<uint8_t*>(*desc);
  }

  if (disk->try_adopt_uboot()) {
    return disk;
  }

  printf("sdhci: full init\n");
  /* Enable internal clock before ALL reset — reset can hang with clock off. */
  if (auto st = disk->set_clock(400000); !st) {
    printf("sdhci: pre-reset clock failed\n");
    return nullptr;
  }
  if (auto st = disk->soft_reset(kResetAll); !st) {
    printf("sdhci: reset failed\n");
    return nullptr;
  }
  if (auto st = disk->init_card(); !st) {
    return nullptr;
  }
  return disk;
}

KStatus SdhciDisk::read_sectors(uint32_t sector, uint32_t count, void* out) {
  const uint32_t nsec = count;
  if (!ready_ || out == nullptr || count == 0) {
    return kerr(KError::Inval);
  }
  if (count > UINT16_MAX || sector > nblocks_ || count > nblocks_ - sector) {
    return kerr(KError::Inval);
  }
  block_begin_io(false, count);
  IrqSave lock;
  auto* buf = static_cast<uint8_t*>(out);
  uint32_t arg = sdhc_ ? sector : sector * BLOCK_SIZE;
  /* Step 1: cap ADMA at 64 KiB (128 sectors) — matches the self-test. */
  constexpr uint32_t kMaxSdmaBlocks = 127;
  constexpr uint32_t kMaxAdmaBlocks = 128;
  while (count > 0) {
    uint32_t n = count;
    if (adma_) {
      if (n > kMaxAdmaBlocks) {
        n = kMaxAdmaBlocks;
      }
    } else if (sdma_ && n > kMaxSdmaBlocks) {
      n = kMaxSdmaBlocks;
    }
    /* Stay inside the 1 GiB EMMC2 DMA window for this buffer. */
    if (adma_ || sdma_) {
      uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(buf));
      if (pa < kDmaPaLimit) {
        uint64_t room = kDmaPaLimit - pa;
        uint32_t max_n = static_cast<uint32_t>(room / BLOCK_SIZE);
        if (max_n == 0) {
          max_n = 1; /* force PIO via use_dma failure on this block */
        }
        if (n > max_n) {
          n = max_n;
        }
      }
    }
    /* Bits 14:12 = DMA boundary; 7 => 512 KiB so SDMA rarely reloads. */
    write32(kBlkSize, BLOCK_SIZE | (7u << 12) | (n << 16));
    uint16_t mode = kXferBlkCountEn | kXferRead;
    if (n > 1) {
      mode = static_cast<uint16_t>(mode | kXferMulti | kXferAutoCmd12);
    }
    bool dma = use_dma(buf, n);
    if (dma) {
      mode = static_cast<uint16_t>(mode | kXferDmaEn);
    }
    xfer_mode_ = mode;
    uint32_t cmd = n > 1 ? 18u : 17u;
    uint32_t resp[4]{};
    auto issue = [&](uint16_t xfer) -> KStatus {
      xfer_mode_ = xfer;
      const bool use = (xfer & kXferDmaEn) != 0;
      if (use) {
        if (auto st = prepare_dma(false, n, buf); !st) {
          return st;
        }
      }
      if (auto st = send_cmd(cmd, arg, resp, true); !st) {
        if (use) {
          (void)soft_reset(kResetDat | kResetCmd);
        }
        return st;
      }
      if (auto st = transfer_data(false, n, buf); !st) {
        (void)send_cmd(12, 0, resp, false);
        (void)soft_reset(kResetDat);
        return st;
      }
      return kok();
    };
    if (auto st = issue(mode); !st) {
      if (!dma) {
        return st;
      }
      /* DMA failed: re-issue this chunk with PIO. */
      mode = static_cast<uint16_t>(mode & ~kXferDmaEn);
      if (auto st2 = issue(mode); !st2) {
        return st2;
      }
    }
    buf += n * BLOCK_SIZE;
    arg += sdhc_ ? n : n * BLOCK_SIZE;
    count -= n;
  }
  block_note_io(false, nsec);
  return kok();
}

KStatus SdhciDisk::write_sectors(uint32_t sector, uint32_t count,
                                 const void* in) {
  const uint32_t nsec = count;
  if (!ready_ || in == nullptr || count == 0) {
    return kerr(KError::Inval);
  }
  if (count > UINT16_MAX || sector > nblocks_ || count > nblocks_ - sector) {
    return kerr(KError::Inval);
  }
  block_begin_io(true, count);
  IrqSave lock;
  auto* buf = static_cast<uint8_t*>(const_cast<void*>(in));
  uint32_t arg = sdhc_ ? sector : sector * BLOCK_SIZE;
  constexpr uint32_t kMaxSdmaBlocks = 127;
  constexpr uint32_t kMaxAdmaBlocks = 128;
  while (count > 0) {
    uint32_t n = count;
    if (adma_) {
      if (n > kMaxAdmaBlocks) {
        n = kMaxAdmaBlocks;
      }
    } else if (sdma_ && n > kMaxSdmaBlocks) {
      n = kMaxSdmaBlocks;
    }
    if (adma_ || sdma_) {
      uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(buf));
      if (pa < kDmaPaLimit) {
        uint64_t room = kDmaPaLimit - pa;
        uint32_t max_n = static_cast<uint32_t>(room / BLOCK_SIZE);
        if (max_n == 0) {
          max_n = 1;
        }
        if (n > max_n) {
          n = max_n;
        }
      }
    }
    write32(kBlkSize, BLOCK_SIZE | (7u << 12) | (n << 16));
    uint16_t mode = kXferBlkCountEn;
    if (n > 1) {
      mode = static_cast<uint16_t>(mode | kXferMulti | kXferAutoCmd12);
    }
    bool dma = use_dma(buf, n);
    if (dma) {
      mode = static_cast<uint16_t>(mode | kXferDmaEn);
    }
    uint32_t cmd = n > 1 ? 25u : 24u;
    uint32_t resp[4]{};
    auto issue = [&](uint16_t xfer) -> KStatus {
      xfer_mode_ = xfer;
      const bool use = (xfer & kXferDmaEn) != 0;
      if (use) {
        if (auto st = prepare_dma(true, n, buf); !st) {
          return st;
        }
      }
      if (auto st = send_cmd(cmd, arg, resp, true); !st) {
        if (use) {
          (void)soft_reset(kResetDat | kResetCmd);
        }
        return st;
      }
      if (auto st = transfer_data(true, n, buf); !st) {
        (void)send_cmd(12, 0, resp, false);
        (void)soft_reset(kResetDat);
        return st;
      }
      return kok();
    };
    if (auto st = issue(mode); !st) {
      if (!dma) {
        return st;
      }
      mode = static_cast<uint16_t>(mode & ~kXferDmaEn);
      if (auto st2 = issue(mode); !st2) {
        return st2;
      }
    }
    buf += n * BLOCK_SIZE;
    arg += sdhc_ ? n : n * BLOCK_SIZE;
    count -= n;
  }
  block_note_io(true, nsec);
  return kok();
}

KStatus SdhciDisk::read(uint32_t block, std::span<uint8_t> out) {
  if (out.size() < BLOCK_SIZE) {
    return kerr(KError::Inval);
  }
  return read_sectors(block, 1, out.data());
}

KStatus SdhciDisk::write(uint32_t block, std::span<const uint8_t> in) {
  if (in.size() < BLOCK_SIZE) {
    return kerr(KError::Inval);
  }
  return write_sectors(block, 1, in.data());
}

#else  /* !DAVEOS_BOARD_RPI4 */

std::unique_ptr<SdhciDisk> SdhciDisk::probe() { return nullptr; }

KStatus SdhciDisk::read(uint32_t, std::span<uint8_t>) {
  return kerr(KError::Nxio);
}
KStatus SdhciDisk::write(uint32_t, std::span<const uint8_t>) {
  return kerr(KError::Nxio);
}
KStatus SdhciDisk::read_sectors(uint32_t, uint32_t, void*) {
  return kerr(KError::Nxio);
}
KStatus SdhciDisk::write_sectors(uint32_t, uint32_t, const void*) {
  return kerr(KError::Nxio);
}

#endif  /* DAVEOS_BOARD_RPI4 */
