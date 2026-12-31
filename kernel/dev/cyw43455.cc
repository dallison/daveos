/* CYW43455 (BCM4345/6) WiFi — SDIO backplane, SDPCM/BCDC/BDC framing. */
#include "cyw43455.h"

#if !defined(DAVEOS_WIFID)
#include "board.h"
#endif

#if defined(DAVEOS_BOARD_RPI4) || defined(DAVEOS_WIFID)

#if defined(DAVEOS_WIFID)
#include <errno.h>
#include <fcntl.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>
#else
#include "cpu.h"
#include "ipv4.h"
#include "irqsave.h"
#include "net.h"
#include "random.h"
#include "thread.h"
#include "timer.h"
#include "vfs.h"
#endif
#include "sdio_bus.h"
#include "wpa_crypto.h"

#include <initializer_list>
#include <new>
#include <span>
#include <stdio.h>
#include <string.h>

namespace {

/* ---- Backplane constants ---- */
constexpr uint32_t kChipId4345 = 0x4345;

/* SBSDIO F1 backplane window registers (byte addressed via CMD52). */
constexpr uint32_t kSbAddrLow = 0x1000a;
constexpr uint32_t kSbAddrMid = 0x1000b;
constexpr uint32_t kSbAddrHigh = 0x1000c;

/* F1 misc control. */
constexpr uint32_t kFuncIntMask = 0x1000e;

/* Backplane base addresses (CYW43455 / CR4). */
constexpr uint32_t kChipCommonBase = 0x18000000u;
constexpr uint32_t kChipIdAddr = kChipCommonBase;
constexpr uint32_t kEromPtr = kChipCommonBase + 0xfc;

/* EROM core IDs and descriptor fields. */
constexpr uint16_t kCoreArmCr4 = 0x83e;
constexpr uint16_t kCoreSdio = 0x829;
constexpr uint16_t kCoreD11 = 0x812;
constexpr uint32_t kEromDescComponent = 0x1;
constexpr uint32_t kEromDescAddress = 0x5;
constexpr uint32_t kEromDescEnd = 0xf;
constexpr uint32_t kEromAddrTypeMask = 0xc0;

/* Core register and wrapper bases, discovered from the EROM by scan_cores(). */
uint32_t sdio_core_base;
uint32_t arm_cr4_base;
uint32_t arm_cr4_wrap;
uint32_t d11_wrap;

/* AI core wrapper registers. */
constexpr uint32_t kWrapResetCtrl = 0x800;
constexpr uint32_t kWrapIoCtrl = 0x408;
constexpr uint32_t kWrapClk = 0x1;
constexpr uint32_t kWrapFgc = 0x2;
constexpr uint32_t kWrapReset = 0x1;
constexpr uint32_t kArmCr4CpuHalt = 0x20;

/* CYW43455 TCM: image at 0x198000 (not 0). Fallback size if CAP probe fails. */
constexpr uint32_t kRamBase = 0x198000u;
constexpr uint32_t kRamSizeFallback = 0xc8000u;

/* CR4 core regs (offsets from arm_cr4_base) for TCM bank sizing. */
constexpr uint32_t kArmCr4Cap = 0x04;
constexpr uint32_t kArmCr4BankIdx = 0x40;
constexpr uint32_t kArmCr4BankInfo = 0x44;
constexpr uint32_t kArmCr4BanksAMask = 0xf;
constexpr uint32_t kArmCr4BanksBMask = 0xf0;
constexpr uint32_t kArmCr4BanksBShift = 4;
constexpr uint32_t kArmCr4BszMask = 0x7f;
constexpr uint32_t kArmCr4BszMult = 8192;
constexpr uint32_t kArmCr4Blk1k = 0x200;

/* 802.11 MAC wrapper ioctrl bits. */
constexpr uint32_t kD11PhyReset = 0x00020000u;
constexpr uint32_t kD11PhyClockEn = 0x00040000u;

/* SDIO function-1 clock / pull-up (CMD52 addresses, not backplane). */
constexpr uint32_t kChipClkCsr = 0x1000e;
constexpr uint32_t kSdioPullUp = 0x1000f;
constexpr uint8_t kClkAlpAvailReq = 0x08;
constexpr uint8_t kClkHtAvailReq = 0x10;
constexpr uint8_t kClkForceAlp = 0x01;
constexpr uint8_t kClkForceHt = 0x02;
constexpr uint8_t kClkForceHwClkReqOff = 0x20;
constexpr uint8_t kClkAlpAvail = 0x40;
constexpr uint8_t kClkHtAvail = 0x80;

/* SDIO/SB registers (backplane offsets from SDIO core). */
constexpr uint32_t kSdioCoreIntStatus = 0x20;
constexpr uint32_t kSdioCoreSbMboxData = 0x48;
constexpr uint32_t kSdpcmProtVersion = 4;
constexpr uint32_t kSdioIntFrameInd = 1u << 6; /* I_HMB_FRAME_IND */

/* F1 watermarks brcmfmac programs for the 43455 once F2 is up. */
constexpr uint32_t kSbsdioWatermark = 0x10008;
constexpr uint32_t kSbsdioDeviceCtl = 0x10009;
constexpr uint32_t kSbsdioMesBusyCtrl = 0x1001d;
constexpr uint8_t kDevCtlF2WmEnab = 0x10;
constexpr uint8_t kMesBusyCtrlEnab = 0x80;
constexpr uint8_t k43455F2Watermark = 0x60;
constexpr uint8_t k43455MesWatermark = 0x50;
constexpr uint32_t kSdioToSbMailbox = 0x10040;
constexpr uint32_t kSdioFuncReady = 0x10043;

/* BCDC and SDPCM. */
constexpr uint32_t kSdpcmHdrLen = 12;
constexpr uint32_t kBcdcHdrLen = 4;
constexpr uint32_t kBcdcDcmdLen = 16;
constexpr uint32_t kBcdcDcmdError = 0x01;
constexpr uint32_t kBcdcDcmdSet = 0x02;
constexpr uint8_t kBdcProtoVer2 = 0x20;
constexpr uint8_t kSdpcmCtrl = 0;
constexpr uint8_t kSdpcmData = 2;

/* Firmware ioctl / iovar command IDs. */
constexpr uint32_t kWlcUp = 2;
constexpr uint32_t kWlcGetBssid = 23;
constexpr uint32_t kWlcSetInfra = 20;
constexpr uint32_t kWlcSetAuth = 22;
constexpr uint32_t kWlcSetWsec = 134;
constexpr uint32_t kWlcSetWpaAuth = 165;
constexpr uint32_t kWlcSetSsid = 26;
constexpr uint32_t kWlcGetVar = 262;
constexpr uint32_t kWlcSetVar = 263;

/* WPA2-PSK values. */
constexpr uint32_t kWsecAes = 4;
constexpr uint32_t kWpaAuthPsk = 0x80;

/* wsec_key: brcmf_wsec_key_le layout and values. */
constexpr size_t kWsecKeyLen = 164;
constexpr uint32_t kCryptoAlgoAesCcm = 4;
constexpr uint32_t kWsecKeyPrimary = 1u << 1;

/* clmload: brcmf_dload_data_le header, chunked like brcmfmac. */
constexpr size_t kClmChunk = 1400;
constexpr uint16_t kDloadHandlerVer = 1u << 12;
constexpr uint16_t kDloadBegin = 0x0002;
constexpr uint16_t kDloadEnd = 0x0004;
constexpr uint16_t kDloadTypeClm = 2;

/* SDPCM frame scratch buffer. 2048 for data, plus headers. */
constexpr size_t kBufSize = 2048;

/* Firmware file paths. */
constexpr const char* kFwBin = "/lib/firmware/brcm/brcmfmac43455-sdio.bin";
constexpr const char* kFwNvram =
    "/lib/firmware/brcm/brcmfmac43455-sdio.raspberrypi,4-model-b.txt";
constexpr const char* kFwNvramFallback =
    "/lib/firmware/brcm/brcmfmac43455-sdio.txt";
constexpr const char* kFwClm = "/lib/firmware/brcm/brcmfmac43455-sdio.clm_blob";

constexpr uint32_t kBlockSize = 64;

/* State. */
bool chip_up;
bool fw_loaded;
bool is_associated;
uint8_t sdpcm_seq;
uint16_t sdpcm_reqid;
uint64_t next_poll_ns;

#if defined(DAVEOS_WIFID)
uint64_t monotonic_ns() {
  timespec ts{};
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    _exit(1);  // No safe way to bound a hardware wait without a clock.
  }
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + ts.tv_nsec;
}
#else
uint64_t monotonic_ns() { return timer.monotonic_ns(); }

/* Nonzero while an ioctl or join owns F2; the timer poll stays out so it
 * cannot consume replies or EAPOL frames meant for the foreground.
 * fg_owner is the thread allowed to touch the shared SDIO buffers. A join
 * sleeps between polls and drops the kernel lock; another thread's transmit
 * must not use those buffers until the join is done. */
int fg_depth;
Thread* fg_owner;
struct FgGuard {
  FgGuard() {
    if (fg_depth == 0) {
      fg_owner = scheduler.current;
    }
    fg_depth++;
  }
  ~FgGuard() {
    fg_depth--;
    if (fg_depth == 0) {
      fg_owner = nullptr;
    }
  }
};
#endif

/* Transmit/receive buffer — shared for simplicity. */
uint8_t txbuf[kBufSize] __attribute__((aligned(4)));
uint8_t rxbuf[kBufSize] __attribute__((aligned(4)));

/* Backplane window tracker. */
uint32_t current_window;

/* ---- Backplane helpers ---- */
KStatus set_backplane_window(uint32_t addr) {
  addr &= ~0x7fffu; /* 32 KiB windows */
  if (addr == current_window) {
    return kok();
  }
  uint8_t lo = static_cast<uint8_t>((addr >> 8) & 0x80);
  uint8_t mid = static_cast<uint8_t>((addr >> 16) & 0xff);
  uint8_t hi = static_cast<uint8_t>((addr >> 24) & 0xff);
  if (auto st = SdioBus::cmd52_write(1, kSbAddrLow, lo); !st) {
    return st;
  }
  if (auto st = SdioBus::cmd52_write(1, kSbAddrMid, mid); !st) {
    return st;
  }
  if (auto st = SdioBus::cmd52_write(1, kSbAddrHigh, hi); !st) {
    return st;
  }
  current_window = addr;
  return kok();
}

KResult<uint32_t> bp_read32(uint32_t addr) {
  if (auto st = set_backplane_window(addr); !st) {
    return kerr_t<uint32_t>(st.error());
  }
  uint32_t val = 0;
  uint32_t offset = addr & 0x7fffu;
  if (offset + 4 > 0x8000u) {
    return kerr_t<uint32_t>(KError::Inval);
  }
  if (auto st = SdioBus::cmd53_read(1, offset | 0x08000u,
                                    &val, 4, false); !st) {
    return kerr_t<uint32_t>(st.error());
  }
  return val;
}

KStatus bp_write32(uint32_t addr, uint32_t val) {
  if (auto st = set_backplane_window(addr); !st) {
    return st;
  }
  uint32_t offset = addr & 0x7fffu;
  return SdioBus::cmd53_write(1, offset | 0x08000u, &val, 4, false);
}

KStatus bp_write_block(uint32_t addr, const uint8_t* data, uint32_t len) {
  while (len > 0) {
    if (auto st = set_backplane_window(addr); !st) {
      return st;
    }
    uint32_t offset = addr & 0x7fffu;
    uint32_t room = 0x8000u - offset;
    uint32_t chunk = room < len ? room : len;
    if (chunk >= kBlockSize) {
      /* CMD53 block count is 9 bits; 512 encodes as 0 = infinite — cap at 511. */
      uint32_t nblocks = chunk / kBlockSize;
      if (nblocks > 511u) {
        nblocks = 511u;
      }
      chunk = nblocks * kBlockSize;
      if (auto st = SdioBus::cmd53_write(1, offset | 0x08000u, data, chunk,
                                         true); !st) {
        printf("cyw43455: bp write block fail addr=%x len=%u\n", addr, chunk);
        return st;
      }
    } else {
      /* Byte mode ≤512; pad to 4 bytes for SB 2_4B accesses. */
      uint8_t pad[64]{};
      uint32_t n = chunk;
      const uint8_t* src = data;
      if ((n & 3u) != 0) {
        memcpy(pad, data, n);
        src = pad;
        n = (n + 3u) & ~3u;
      }
      if (auto st = SdioBus::cmd53_write(1, offset | 0x08000u, src, n,
                                         false); !st) {
        printf("cyw43455: bp write byte fail addr=%x len=%u\n", addr, n);
        return st;
      }
      chunk = chunk; /* advance by logical bytes, not pad */
    }
    addr += chunk;
    data += chunk;
    len -= chunk;
  }
  return kok();
}

/* Check DMA in both directions against PIO, using chip RAM that the firmware
 * image is about to overwrite. This has to happen before F2 is used: a FIFO
 * read that goes wrong cannot be repeated. Leaves the bus on PIO on failure. */
void check_dma() {
  if (!SdioBus::dma_enabled()) {
    return;
  }
  for (size_t i = 0; i < kBufSize; i++) {
    txbuf[i] = static_cast<uint8_t>(i * 7u + (i >> 8) + 1u);
  }
  const uint32_t reg = (kRamBase & 0x7fffu) | 0x08000u;
  bool ok = static_cast<bool>(bp_write_block(kRamBase, txbuf, kBufSize));
  for (bool dma : {false, true}) {
    if (!ok || !SdioBus::dma_enabled()) {
      ok = false;
      break;
    }
    SdioBus::set_dma_enabled(dma);
    memset(rxbuf, 0, kBufSize);
    ok = static_cast<bool>(
             SdioBus::cmd53_read(1, reg, rxbuf, kBufSize, true)) &&
         memcmp(txbuf, rxbuf, kBufSize) == 0;
    if (!dma) {
      SdioBus::set_dma_enabled(true);
    }
  }
  SdioBus::set_dma_enabled(ok);
  printf("cyw43455: sdio %s\n", ok ? "dma" : "pio (dma self-test failed)");
}

/* ---- Chip ID check ---- */
bool verify_chip() {
  auto id = bp_read32(kChipIdAddr);
  if (!id) {
    printf("cyw43455: cannot read chip id\n");
    return false;
  }
  uint16_t chip = static_cast<uint16_t>(*id & 0xffff);
  uint16_t rev = static_cast<uint16_t>((*id >> 16) & 0xf);
  printf("cyw43455: chip=%04x rev=%u\n", chip, rev);
  if (chip != kChipId4345) {
    printf("cyw43455: unexpected chip id\n");
    return false;
  }
  return true;
}

/* ---- Core discovery ---- */
/* Walk the enumeration ROM: each core is a component-id pair followed by
 * address descriptors (type 0 = register base, 0x80/0xc0 = wrapper). */
bool scan_cores() {
  auto ptr = bp_read32(kEromPtr);
  if (!ptr) {
    printf("cyw43455: cannot read erom pointer\n");
    return false;
  }
  uint32_t erom = *ptr & 0xfffff000u;
  uint16_t core_id = 0;
  bool got_base = false;
  bool got_wrap = false;
  for (int i = 0; i < 512; i++) {
    auto d = bp_read32(erom);
    if (!d) {
      printf("cyw43455: erom read failed at %08x\n", erom);
      return false;
    }
    uint32_t desc = *d;
    erom += 4;
    uint32_t type = desc & 0xfu;
    if (type == kEromDescEnd) {
      break;
    }
    if (type == kEromDescComponent) {
      core_id = static_cast<uint16_t>((desc >> 8) & 0xfffu);
      erom += 4; /* component-id B word */
      got_base = false;
      got_wrap = false;
    } else if (type == kEromDescAddress) {
      uint32_t addr = desc & 0xfffff000u;
      uint32_t atype = desc & kEromAddrTypeMask;
      if (atype == 0 && !got_base) {
        got_base = true;
        if (core_id == kCoreArmCr4) {
          arm_cr4_base = addr;
        } else if (core_id == kCoreSdio) {
          sdio_core_base = addr;
        }
      } else if ((atype == 0x80u || atype == 0xc0u) && !got_wrap) {
        got_wrap = true;
        if (core_id == kCoreArmCr4) {
          arm_cr4_wrap = addr;
        } else if (core_id == kCoreD11) {
          d11_wrap = addr;
        }
      }
      /* Skip trailing words: 64-bit base, then an optional size word. */
      if ((desc & 0x8u) != 0) {
        erom += 4;
      }
      if ((desc & 0x30u) == 0x30u) {
        auto sz = bp_read32(erom);
        erom += 4;
        if (sz && (*sz & 0x8u) != 0) {
          erom += 4;
        }
      }
    }
  }
  printf("cyw43455: cores cr4=%08x wrap=%08x d11wrap=%08x sdio=%08x\n",
         arm_cr4_base, arm_cr4_wrap, d11_wrap, sdio_core_base);
  if (arm_cr4_base == 0 || arm_cr4_wrap == 0 || d11_wrap == 0 ||
      sdio_core_base == 0) {
    printf("cyw43455: required core missing from erom\n");
    return false;
  }
  return true;
}

/* ---- Firmware download ---- */
/* Read the entire file, rejecting oversized images rather than truncating. */
size_t load_vfs_file(const char* path, uint8_t* buf, size_t capacity) {
#if defined(DAVEOS_WIFID)
  const int fd = open(path, O_RDONLY);
  if (fd < 0) return 0;
  size_t used = 0;
  for (;;) {
    uint8_t extra;
    const ssize_t n = used < capacity ? read(fd, buf + used, capacity - used)
                                      : read(fd, &extra, 1);
    if (n < 0 && errno == EINTR) continue;
    if (n == 0) break;
    if (n < 0 || used == capacity) {
      used = 0;
      break;
    }
    used += static_cast<size_t>(n);
  }
  close(fd);
  return used;
#else
  /* Block-backed files have no vnode buffer — use read_kernel. */
  auto vn = vfs.lookup(path);
  if (!vn || capacity == 0) {
    return 0;
  }
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    DaveWireStatus st{};
    if (!vn->fs()->inode_status(vn->fs_id(), &st) || st.size == 0) {
      return 0;
    }
    size_t sz = static_cast<size_t>(st.size);
    if (sz > capacity) {
      return 0;
    }
    auto got = vn->fs()->read_kernel(vn->fs_id(), 0, buf, sz);
    if (!got || *got != sz) {
      return 0;
    }
    return sz;
  }
  if (vn->data() == nullptr || vn->size() == 0 || vn->size() > capacity) {
    return 0;
  }
  memcpy(buf, vn->data(), vn->size());
  return vn->size();
#endif
}

/* Condense nvram text like brcmf_fw_nvram_strip / plan9 condense:
 * drop comments and blank lines, turn each entry into `key=value\0`,
 * add a final `\0`, pad to 4 bytes. Does NOT append the length token —
 * that is written separately at ram_top-4. */
size_t parse_nvram(uint8_t* raw, size_t len) {
  /* Work in a scratch so we can rebuild in place from the original text. */
  uint8_t* scratch = new (std::nothrow) uint8_t[len + 8];
  if (scratch == nullptr) {
    return 0;
  }
  size_t n = 0;
  size_t line_start = 0;
  bool in_comment = false;
  for (size_t i = 0; i < len; i++) {
    if (n + 6 >= len + 8) {
      break;
    }
    uint8_t byte = raw[i];
    if (byte == '\r') {
      continue;
    }
    if (byte == '\n') {
      in_comment = false;
      if (n > line_start) {
        scratch[n++] = '\0';
        line_start = n;
      }
      continue;
    }
    if (byte == '#') {
      in_comment = true;
      continue;
    }
    if (in_comment) {
      continue;
    }
    scratch[n++] = byte;
  }
  if (n > line_start) {
    scratch[n++] = '\0';
  }
  scratch[n++] = '\0'; /* end-of-block */
  while ((n & 3u) != 0) {
    scratch[n++] = '\0';
  }
  memcpy(raw, scratch, n);
  delete[] scratch;
  return n;
}

void delay_ms(uint32_t ms) {
  if (ms == 0) {
    return;
  }
#if defined(DAVEOS_WIFID)
  timespec duration{ms / 1000, (ms % 1000) * 1000000L};
  while (nanosleep(&duration, &duration) < 0 && errno == EINTR) {
  }
#else
  if (scheduler.started_flag() != 0) {
    uint32_t ticks = (ms + 9u) / 10u;
    if (ticks == 0) {
      ticks = 1;
    }
    scheduler.delay(ticks);
    return;
  }
  const uint64_t end =
      timer.monotonic_ns() + static_cast<uint64_t>(ms) * 1000000ull;
  while (timer.monotonic_ns() < end) {
  }
#endif
}

void delay_us(uint32_t us) {
  const uint64_t end = monotonic_ns() + static_cast<uint64_t>(us) * 1000ull;
  while (monotonic_ns() < end) {
  }
}

/* AXI core wrapper: assert reset with ioctrl = reset_bits|FGC|CLK. */
KStatus core_disable(uint32_t wrap, uint32_t pre_bits, uint32_t reset_bits) {
  auto rc = bp_read32(wrap + kWrapResetCtrl);
  if (!rc) {
    return kerr(rc.error());
  }
  if ((*rc & kWrapReset) != 0) {
    if (auto st = bp_write32(wrap + kWrapIoCtrl,
                             reset_bits | kWrapFgc | kWrapClk); !st) {
      return st;
    }
    (void)bp_read32(wrap + kWrapIoCtrl);
    return kok();
  }
  if (auto st = bp_write32(wrap + kWrapIoCtrl,
                           pre_bits | kWrapFgc | kWrapClk); !st) {
    return st;
  }
  (void)bp_read32(wrap + kWrapIoCtrl);
  if (auto st = bp_write32(wrap + kWrapResetCtrl, kWrapReset); !st) {
    return st;
  }
  delay_us(10);
  for (int i = 0; i < 2000; i++) {
    auto v = bp_read32(wrap + kWrapResetCtrl);
    if (v && (*v & kWrapReset) != 0) {
      break;
    }
    delay_us(50);
  }
  if (auto st = bp_write32(wrap + kWrapIoCtrl,
                           reset_bits | kWrapFgc | kWrapClk); !st) {
    return st;
  }
  (void)bp_read32(wrap + kWrapIoCtrl);
  return kok();
}

/* Reset then leave reset with ioctrl = post_bits|CLK. */
KStatus core_reset(uint32_t wrap, uint32_t pre_bits, uint32_t reset_bits,
                   uint32_t post_bits) {
  if (auto st = core_disable(wrap, pre_bits, reset_bits); !st) {
    return st;
  }
  for (int i = 0; i < 2000; i++) {
    (void)bp_write32(wrap + kWrapResetCtrl, 0);
    auto v = bp_read32(wrap + kWrapResetCtrl);
    if (v && (*v & kWrapReset) == 0) {
      break;
    }
    delay_us(50);
  }
  if (auto st = bp_write32(wrap + kWrapIoCtrl, post_bits | kWrapClk); !st) {
    return st;
  }
  (void)bp_read32(wrap + kWrapIoCtrl);
  return kok();
}

bool force_alp_clock() {
  if (!SdioBus::cmd52_write(1, kChipClkCsr,
                            kClkForceHwClkReqOff | kClkAlpAvailReq)) {
    return false;
  }
  for (int i = 0; i < 1000; i++) {
    auto csr = SdioBus::cmd52_read(1, kChipClkCsr);
    if (csr && (*csr & kClkAlpAvail) != 0) {
      (void)SdioBus::cmd52_write(1, kChipClkCsr,
                                 kClkForceHwClkReqOff | kClkForceAlp);
      delay_us(65);
      (void)SdioBus::cmd52_write(1, kSdioPullUp, 0);
      return true;
    }
    delay_ms(1);
  }
  printf("cyw43455: ALP clock timeout\n");
  return false;
}

/* brcmfmac download_firmware runs with bus->alp_only = true: only ALP is
 * requested during the CR4 image/nvram download. */
bool request_alp_clock() {
  if (!SdioBus::cmd52_write(1, kChipClkCsr, kClkAlpAvailReq)) {
    printf("cyw43455: ALP req write failed\n");
    return false;
  }
  for (int i = 0; i < 1000; i++) {
    auto now = SdioBus::cmd52_read(1, kChipClkCsr);
    if (now && (*now & kClkAlpAvail) != 0) {
      return true;
    }
    delay_ms(1);
  }
  printf("cyw43455: ALP_AVAIL timeout\n");
  return false;
}

/* brcmfmac sets alp_only = false after download, then requests HT
 * (CLK_AVAIL) before using F2: "needed to generate F2 interrupt". */
bool request_ht_clock() {
  if (!SdioBus::cmd52_write(1, kChipClkCsr, kClkHtAvailReq)) {
    printf("cyw43455: HT req write failed\n");
    return false;
  }
  for (int i = 0; i < 1500; i++) {
    auto now = SdioBus::cmd52_read(1, kChipClkCsr);
    if (now && (*now & kClkHtAvail) != 0) {
      return true;
    }
    delay_ms(1);
  }
  auto last = SdioBus::cmd52_read(1, kChipClkCsr);
  printf("cyw43455: HT_AVAIL timeout csr=%02x\n", last ? *last : 0xff);
  return false;
}

/* brcmfmac CLK_SDONLY after set_active: drop the HT request. */
void drop_ht_request() {
  (void)SdioBus::cmd52_write(1, kChipClkCsr, 0);
}

/* Keep-SDIO-On — required for SDIO core rev >= 12 or the chip naps. */
void enable_kso() {
  constexpr uint32_t kSleepCsr = 0x1001Fu;
  auto val = SdioBus::cmd52_read(1, kSleepCsr);
  if (!val) {
    return;
  }
  if ((*val & 0x01u) == 0) {
    (void)SdioBus::cmd52_write(1, kSleepCsr,
                               static_cast<uint8_t>(*val | 0x01u));
    delay_ms(2);
  }
  (void)SdioBus::cmd52_read(1, kSleepCsr);
}

uint32_t cr4_ram_size() {
  auto cap = bp_read32(arm_cr4_base + kArmCr4Cap);
  if (!cap) {
    return kRamSizeFallback;
  }
  uint32_t nab = (*cap & kArmCr4BanksAMask);
  uint32_t nbb = (*cap & kArmCr4BanksBMask) >> kArmCr4BanksBShift;
  uint32_t total = 0;
  for (uint32_t idx = 0; idx < nab + nbb; idx++) {
    if (!bp_write32(arm_cr4_base + kArmCr4BankIdx, idx)) {
      return kRamSizeFallback;
    }
    auto info = bp_read32(arm_cr4_base + kArmCr4BankInfo);
    if (!info) {
      return kRamSizeFallback;
    }
    uint32_t blk = kArmCr4BszMult;
    if ((*info & kArmCr4Blk1k) != 0) {
      blk >>= 3;
    }
    total += ((*info & kArmCr4BszMask) + 1) * blk;
  }
  return total != 0 ? total : kRamSizeFallback;
}

bool wait_f2_ready() {
  /* Do not use SdioBus::enable_function here: it only waits 1s, and the
   * 43455 firmware often needs several seconds after CR4 release before
   * F2 reports ready. Set the CCCR enable bit, then poll up to ~4s. */
  constexpr uint32_t kCccrIoEnable = 0x02;
  constexpr uint32_t kCccrIoReady = 0x03;
  auto cur = SdioBus::cmd52_read(0, kCccrIoEnable);
  if (!cur) {
    printf("cyw43455: enable F2 read failed\n");
    return false;
  }
  uint8_t enable = static_cast<uint8_t>(*cur | (1u << 2));
  if (auto st = SdioBus::cmd52_write(0, kCccrIoEnable, enable); !st) {
    printf("cyw43455: enable F2 write failed\n");
    return false;
  }
  for (int i = 0; i < 400; i++) {
    auto val = SdioBus::cmd52_read(0, kCccrIoReady);
    if (val && (*val & (1u << 2)) != 0) {
      return true;
    }
    delay_ms(10);
  }
  auto last = SdioBus::cmd52_read(0, kCccrIoReady);
  auto csr = SdioBus::cmd52_read(1, kChipClkCsr);
  printf("cyw43455: F2 ready timeout ioready=%02x csr=%02x\n",
         last ? *last : 0xff, csr ? *csr : 0xff);
  return false;
}

bool download_firmware() {
  enable_kso();

  /* Pi brcmfmac43455-sdio.bin is ~602 KiB; TCM is 0xc8000. */
  constexpr size_t kFwMax = 1024u * 1024u;
  uint8_t* fw = new (std::nothrow) uint8_t[kFwMax];
  if (fw == nullptr) {
    printf("cyw43455: cannot allocate firmware buffer\n");
    return false;
  }

  size_t fw_len = load_vfs_file(kFwBin, fw, kFwMax);
  if (fw_len < 8) {
    printf("cyw43455: firmware %s missing or incomplete\n", kFwBin);
    delete[] fw;
    return false;
  }
  printf("cyw43455: firmware %zu bytes\n", fw_len);

  if (!force_alp_clock()) {
    delete[] fw;
    return false;
  }
  /* Download runs on ALP only (brcmfmac alp_only during download). */
  if (!request_alp_clock()) {
    printf("cyw43455: continuing without ALP request\n");
  }

  /* Halt CR4 into a known reset state before writing TCM. */
  auto io = bp_read32(arm_cr4_wrap + kWrapIoCtrl);
  uint32_t halt = (io && ((*io & kArmCr4CpuHalt) != 0)) ? kArmCr4CpuHalt : 0;
  if (!halt) {
    halt = kArmCr4CpuHalt;
  }
  if (auto st = core_reset(arm_cr4_wrap, halt, kArmCr4CpuHalt, kArmCr4CpuHalt);
      !st) {
    printf("cyw43455: CR4 halt failed\n");
    delete[] fw;
    return false;
  }
  /* Keep 802.11 MAC in reset with PHY clocked during download. */
  /* CR4 parts: leave D11 disabled and in reset; the firmware enables it. */
  (void)core_disable(d11_wrap, kD11PhyReset | kD11PhyClockEn, kD11PhyClockEn);

  uint32_t ram_size = cr4_ram_size();
  printf("cyw43455: tcm ram=%u at %x\n", ram_size, kRamBase);
  if (fw_len > ram_size) {
    printf("cyw43455: firmware %zu > ram %u\n", fw_len, ram_size);
    delete[] fw;
    return false;
  }

  check_dma();

  /* Image at TCM base (0x198000), not address 0. */
  if (auto st = bp_write_block(kRamBase, fw, static_cast<uint32_t>(fw_len));
      !st) {
    printf("cyw43455: firmware write failed\n");
    delete[] fw;
    return false;
  }

  /* Save reset vector (first LE word) before reusing the buffer for nvram. */
  uint32_t rstvec = 0;
  memcpy(&rstvec, fw, sizeof(rstvec));

  /* Spot-check TCM so a silent write failure is obvious. */
  auto w0 = bp_read32(kRamBase);
  auto w1 = bp_read32(kRamBase + 4);
  uint32_t expect1 = 0;
  memcpy(&expect1, fw + 4, 4);
  if (!w0 || *w0 != rstvec || !w1 || *w1 != expect1) {
    printf("cyw43455: TCM verify fail got %08x %08x want %08x %08x\n",
           w0 ? *w0 : 0xffffffffu, w1 ? *w1 : 0xffffffffu, rstvec, expect1);
    delete[] fw;
    return false;
  }

  /* parse_nvram adds terminators and alignment padding in place. */
  size_t nv_len = load_vfs_file(kFwNvram, fw, kFwMax - 8);
  if (nv_len == 0) {
    nv_len = load_vfs_file(kFwNvramFallback, fw, kFwMax - 8);
  }
  if (nv_len > 0) {
    nv_len = parse_nvram(fw, nv_len);
    printf("cyw43455: nvram %zu bytes\n", nv_len);
    /* Vars just below the 4-byte token at the top of TCM. */
    uint32_t ram_top = kRamBase + ram_size;
    uint32_t nv_addr = ram_top - 4u - static_cast<uint32_t>(nv_len);
    if (nv_addr < kRamBase + static_cast<uint32_t>(fw_len)) {
      printf("cyw43455: nvram overlaps firmware\n");
      delete[] fw;
      return false;
    }
    if (auto st = bp_write_block(nv_addr, fw, static_cast<uint32_t>(nv_len));
        !st) {
      printf("cyw43455: nvram write failed\n");
      delete[] fw;
      return false;
    }
    /* Token: low half = word count, high half = its bitwise complement. */
    uint32_t word_count = static_cast<uint32_t>(nv_len / 4u);
    uint32_t token = ((~word_count) << 16) | (word_count & 0xffffu);
    if (auto st = bp_write32(ram_top - 4, token); !st) {
      printf("cyw43455: nvram token write failed\n");
      delete[] fw;
      return false;
    }
  } else {
    printf("cyw43455: no nvram found\n");
  }

  delete[] fw;

  /* CR4 fetches the reset vector from address 0; image lives at kRamBase. */
  if (auto st = bp_write32(0, rstvec); !st) {
    printf("cyw43455: rstvec write failed\n");
    return false;
  }
  (void)bp_write32(sdio_core_base + kSdioCoreIntStatus, 0xffffffffu);

  if (auto st = core_reset(arm_cr4_wrap, kArmCr4CpuHalt, 0, 0); !st) {
    printf("cyw43455: CR4 release failed\n");
    return false;
  }
  printf("cyw43455: ARM released\n");

  drop_ht_request();
  (void)bp_write32(sdio_core_base + kSdioCoreSbMboxData,
                   kSdpcmProtVersion << 16);

  /* brcmfmac: after download, request HT before F2 is used. */
  if (!request_ht_clock()) {
    printf("cyw43455: continuing without HT after download\n");
  }
  if (!wait_f2_ready()) {
    return false;
  }
  (void)SdioBus::cmd52_write(1, kSbsdioWatermark, k43455F2Watermark);
  if (auto devctl = SdioBus::cmd52_read(1, kSbsdioDeviceCtl)) {
    (void)SdioBus::cmd52_write(1, kSbsdioDeviceCtl,
                               static_cast<uint8_t>(*devctl | kDevCtlF2WmEnab));
  }
  (void)SdioBus::cmd52_write(1, kSbsdioMesBusyCtrl,
                             k43455MesWatermark | kMesBusyCtrlEnab);
  return true;
}

/* ---- SDPCM / BCDC framing ---- */
void build_sdpcm(uint8_t* buf, uint16_t len, uint8_t channel, uint8_t seq) {
  memset(buf, 0, kSdpcmHdrLen);
  /* HW header: frame length (LE16) + ~length (LE16). */
  buf[0] = static_cast<uint8_t>(len);
  buf[1] = static_cast<uint8_t>(len >> 8);
  uint16_t notlen = static_cast<uint16_t>(~len);
  buf[2] = static_cast<uint8_t>(notlen);
  buf[3] = static_cast<uint8_t>(notlen >> 8);
  /* SW header word 0: seq, channel, next length, data offset. */
  buf[4] = seq;
  buf[5] = channel;
  buf[6] = 0;
  buf[7] = static_cast<uint8_t>(kSdpcmHdrLen);
  /* SW header word 1: flow-control mask, window; rest reserved. */
}

/* BCDC dcmd header: cmd, len, flags (set bit, request id << 16), status. */
void build_bcdc_ctrl(uint8_t* buf, uint32_t cmd, uint16_t len, uint16_t id,
                     bool set) {
  uint32_t words[4] = {
      cmd, len, (static_cast<uint32_t>(id) << 16) | (set ? kBcdcDcmdSet : 0u),
      0};
  memcpy(buf, words, sizeof(words));
}

/* F2 FIFO transfers: byte-mode CMD53 allows at most 512 bytes, and the
 * Pi SDHCI PIO buffer is happiest with 64-byte chunks (same as brcmfmac /
 * the reference CYW stack). Never issue a single CMD53 larger than that. */
KStatus f2_write(const uint8_t* data, uint32_t len) {
  if (data == nullptr || len == 0 || (len & 3u) != 0) {
    return kerr(KError::Inval);
  }
  /* One block-mode CMD53 per frame, as brcmfmac does. */
  if ((len % kBlockSize) == 0 && len / kBlockSize <= 511u) {
    return SdioBus::cmd53_write(2, 0, data, len, true);
  }
  uint32_t off = 0;
  while (off < len) {
    uint32_t chunk = len - off;
    if (chunk > kBlockSize) {
      chunk = kBlockSize;
    }
    if (auto st = SdioBus::cmd53_write(2, 0, data + off, chunk, false); !st) {
      return st;
    }
    off += chunk;
  }
  return kok();
}

/* Read one SDPCM frame from F2: one block for the HW length, then the rest
 * in a single block-mode CMD53, rounded up to whole blocks. The chip pads
 * reads past the end of a frame; brcmfmac relies on the same thing. */
KStatus f2_read_frame(uint8_t (&buf)[kBufSize], uint16_t& out_len,
                      [[maybe_unused]] bool regular_poll = false) {
  static_assert(kBufSize >= kBlockSize && kBufSize % kBlockSize == 0);
  if (auto st = SdioBus::cmd53_read(2, 0, buf, kBlockSize, false); !st) {
    return st;
  }
  uint16_t frame_len = static_cast<uint16_t>(buf[0]) |
                       (static_cast<uint16_t>(buf[1]) << 8);
  uint16_t not_len = static_cast<uint16_t>(buf[2]) |
                     (static_cast<uint16_t>(buf[3]) << 8);
  if (frame_len == 0 || static_cast<uint16_t>(~frame_len) != not_len) {
    return kerr(KError::Fault);
  }
#if defined(DAVEOS_WIFID)
  if (regular_poll && is_associated) {
    KStatus status = kok();
    if (wifi_try_receive(buf, frame_len, status)) {
      out_len = 0;
      return status;  // A consumed or failed FIFO transfer cannot be retried.
    }
  }
#endif
  /* A glommed burst is one SDPCM frame larger than the buffer. The length
   * is real, so the rest of the frame has to be consumed or the FIFO stays
   * mid-frame and every later read fails. */
  bool oversized = frame_len > kBufSize;
  uint32_t need = (frame_len + kBlockSize - 1) & ~(kBlockSize - 1);
  uint32_t got = kBlockSize;
  while (got < need) {
    uint32_t chunk = need - got;
    if (chunk > kBufSize) {
      chunk = kBufSize; /* only when oversized */
    }
    uint8_t* dst = oversized ? buf : buf + got;
    if (auto st = SdioBus::cmd53_read(2, 0, dst, chunk, true); !st) {
      return st;
    }
    got += chunk;
  }
  if (oversized) {
    static bool warned = false;
    if (!warned) {
      warned = true;
      printf("cyw43455: dropped oversized SDPCM frame (%u)\n", frame_len);
    }
    out_len = 0;
    return kok();
  }
  out_len = frame_len;
  return kok();
}

/* The firmware raises FRAME_IND in the SDIO core's intstatus when frames are
 * queued; it is cleared here and the caller reads until the FIFO is empty. */
bool f2_data_pending() {
  auto status = bp_read32(sdio_core_base + kSdioCoreIntStatus);
  if (!status || (*status & kSdioIntFrameInd) == 0) {
    return false;
  }
  (void)bp_write32(sdio_core_base + kSdioCoreIntStatus, kSdioIntFrameInd);
  return true;
}

/* Send a BCDC ioctl (set/get) over SDPCM control channel.
 * |payload| is copied after the 16-byte BCDC header. */
KStatus ioctl(uint32_t cmd, bool set, const void* payload, uint16_t pay_len,
              void* resp, uint16_t resp_cap) {
#if !defined(DAVEOS_WIFID)
  FgGuard guard;
#endif
  /* The firmware answers in the request buffer, so a get carries room for
   * the response. */
  uint16_t buf_len = pay_len > resp_cap ? pay_len : resp_cap;
  uint16_t total = static_cast<uint16_t>(kSdpcmHdrLen + kBcdcDcmdLen + buf_len);
  if (total > kBufSize) {
    return kerr(KError::Inval);
  }
  /* Round up to 64-byte alignment for SDIO. */
  uint16_t padded = static_cast<uint16_t>((total + kBlockSize - 1) &
                                          ~(kBlockSize - 1));

  uint16_t id = sdpcm_reqid++;
  memset(txbuf, 0, padded);
  build_sdpcm(txbuf, total, kSdpcmCtrl, sdpcm_seq++);
  build_bcdc_ctrl(txbuf + kSdpcmHdrLen, cmd, buf_len, id, set);
  if (payload != nullptr && pay_len > 0) {
    memcpy(txbuf + kSdpcmHdrLen + kBcdcDcmdLen, payload, pay_len);
  }

  if (auto st = f2_write(txbuf, padded); !st) {
    printf("cyw43455: ioctl %u send failed\n", cmd);
    return st;
  }

  /* Wait for a response. */
  for (int attempt = 0; attempt < 200; attempt++) {
    delay_us(2000);

    if (!f2_data_pending()) {
      continue;
    }

    for (int n = 0; n < 16; n++) {
      memset(rxbuf, 0, kBufSize);
      uint16_t frame_len = 0;
      if (auto st = f2_read_frame(rxbuf, frame_len); !st) {
        break;
      }
      if (frame_len < kSdpcmHdrLen + kBcdcDcmdLen) {
        continue; /* drained an oversized frame, or a runt */
      }
      if ((rxbuf[5] & 0x0fu) != kSdpcmCtrl) {
        continue; /* Event or data frame; not ours. */
      }
      uint8_t data_off = rxbuf[7];
      if (data_off < kSdpcmHdrLen || data_off + kBcdcDcmdLen > frame_len) {
        continue;
      }
      uint32_t flags = 0;
      int32_t status = 0;
      memcpy(&flags, rxbuf + data_off + 8, 4);
      memcpy(&status, rxbuf + data_off + 12, 4);
      if ((flags >> 16) != id) {
        continue;
      }
      if ((flags & kBcdcDcmdError) != 0 || status != 0) {
        printf("cyw43455: ioctl %u error status=%d\n", cmd, status);
        return kerr(KError::Fault);
      }
      if (resp != nullptr && resp_cap > 0) {
        uint16_t avail =
            static_cast<uint16_t>(frame_len - data_off - kBcdcDcmdLen);
        if (avail > resp_cap) {
          avail = resp_cap;
        }
        memcpy(resp, rxbuf + data_off + kBcdcDcmdLen, avail);
      }
      return kok();
    }
  }
  printf("cyw43455: ioctl %u timeout\n", cmd);
  return kerr(KError::Fault);
}

/* Convenience: ioctl set with a uint32 value. */
KStatus ioctl_set_u32(uint32_t cmd, uint32_t val) {
  return ioctl(cmd, true, &val, 4, nullptr, 0);
}

/* iovar set: "varname\0" + value bytes. */
KStatus iovar_set(const char* name, const void* val, uint16_t val_len) {
  size_t nlen = strlen(name) + 1;
  uint16_t total = static_cast<uint16_t>(nlen + val_len);
  /* Large enough for a clmload chunk. */
  static uint8_t tmp[1536];
  if (total > sizeof(tmp)) {
    return kerr(KError::Inval);
  }
  memcpy(tmp, name, nlen);
  if (val != nullptr && val_len > 0) {
    memcpy(tmp + nlen, val, val_len);
  }
  auto status = ioctl(kWlcSetVar, true, tmp, total, nullptr, 0);
#if defined(DAVEOS_WIFID)
  explicit_bzero(tmp, total);  // wsec_key carries plaintext key material.
#endif
  return status;
}

KStatus iovar_set_u32(const char* name, uint32_t val) {
  return iovar_set(name, &val, 4);
}

void drain_rx(bool regular_poll);
void sup_begin(const char* ssid, const char* psk);
bool sup_active();
bool sup_done();

/* Copy the RSN IE the firmware put in its association request into |out|
 * (the AP rejects message 2 unless its IE matches byte for byte). Returns
 * the IE length, or 0 if there is none. */
constexpr size_t kAssocInfoMax = 512; /* the firmware rejects smaller */
size_t fetch_assoc_rsn_ie(std::span<uint8_t> out) {
  static uint8_t ies[kAssocInfoMax];
  memset(ies, 0, sizeof(ies));
  if (auto st = ioctl(kWlcGetVar, false, "assoc_info", 11, ies, sizeof(ies));
      !st) {
    return 0;
  }
  uint32_t req_len = 0; /* request IE length, then response IE length */
  memcpy(&req_len, ies, 4);
  memset(ies, 0, sizeof(ies));
  if (auto st = ioctl(kWlcGetVar, false, "assoc_req_ies", 14, ies,
                      sizeof(ies));
      !st) {
    return 0;
  }
  size_t n = req_len < sizeof(ies) ? req_len : sizeof(ies);
  for (size_t p = 0; p + 2 <= n; p += 2u + ies[p + 1]) {
    size_t ie_len = 2u + ies[p + 1];
    if (ies[p] == 0x30 && p + ie_len <= n && ie_len <= out.size()) {
      memcpy(out.data(), ies + p, ie_len);
      return ie_len;
    }
  }
  return 0;
}

/* RSN IE for WPA2-PSK/CCMP. Given to the firmware via "wpaie" so the
 * association request carries exactly the IE that message 2 repeats. */
constexpr uint8_t kRsnIe[] = {0x30, 0x14, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
                              0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00,
                              0x00, 0x0f, 0xac, 0x02, 0x00, 0x00};
constexpr size_t kRsnIeMax = 64;

/* ---- WPA2 join ---- */
KStatus do_join_wpa2(const char* ssid, const char* psk) {
#if !defined(DAVEOS_WIFID)
  FgGuard guard;
#endif
  is_associated = false;
  sup_begin(ssid, psk);

  /* WLC_UP */
  if (auto st = ioctl(kWlcUp, true, nullptr, 0, nullptr, 0); !st) {
    printf("cyw43455: WLC_UP failed\n");
    return st;
  }

  /* INFRA = 1 */
  if (auto st = ioctl_set_u32(kWlcSetInfra, 1); !st) {
    printf("cyw43455: set INFRA failed\n");
    return st;
  }

  /* auth = 0 (open system) */
  if (auto st = ioctl_set_u32(kWlcSetAuth, 0); !st) {
    printf("cyw43455: set auth failed\n");
    return st;
  }

  /* wsec = 4 (AES-CCMP) */
  if (auto st = ioctl_set_u32(kWlcSetWsec, kWsecAes); !st) {
    printf("cyw43455: set wsec failed\n");
    return st;
  }

  /* wpa_auth = 0x80 (WPA2-PSK) */
  if (auto st = ioctl_set_u32(kWlcSetWpaAuth, kWpaAuthPsk); !st) {
    printf("cyw43455: set wpa_auth failed\n");
    return st;
  }

  /* The firmware has no onboard supplicant; the host runs the handshake. */
  if (auto st = iovar_set("wpaie", kRsnIe, sizeof(kRsnIe)); !st) {
    printf("cyw43455: set wpaie failed\n");
    return st;
  }

  /* WLC_SET_SSID: join. */
  struct {
    uint32_t ssid_len;
    uint8_t ssid[32];
    uint32_t pad[2]; /* scan type, bssid */
  } join;
  memset(&join, 0, sizeof(join));
  size_t slen = strlen(ssid);
  if (slen > 32) {
    slen = 32;
  }
  join.ssid_len = static_cast<uint32_t>(slen);
  memcpy(join.ssid, ssid, slen);
  if (auto st = ioctl(kWlcSetSsid, true, &join, sizeof(join),
                      nullptr, 0); !st) {
    printf("cyw43455: join failed\n");
    return st;
  }

  printf("cyw43455: join requested\n");

  /* Drain RX (which feeds EAPOL to the supplicant) until the 4-way
   * handshake has installed keys and the firmware reports a BSSID. */
  constexpr uint64_t kJoinBudgetNs = 15000000000ull;
  const uint64_t deadline = monotonic_ns() + kJoinBudgetNs;
  uint8_t bssid[6]{};
  while (monotonic_ns() < deadline) {
    drain_rx(/*regular_poll=*/false);
    if (!sup_active()) return kerr(KError::Io);
    if (sup_done()) {
      memset(bssid, 0, sizeof(bssid));
      if (auto st = ioctl(kWlcGetBssid, false, nullptr, 0, bssid, 6); st) {
        bool nonzero = false;
        for (int i = 0; i < 6; ++i) {
          if (bssid[i] != 0) {
            nonzero = true;
            break;
          }
        }
        if (nonzero) {
          is_associated = true;
          printf("cyw43455: associated %02x:%02x:%02x:%02x:%02x:%02x\n",
                 bssid[0], bssid[1], bssid[2], bssid[3], bssid[4],
                 bssid[5]);
          return kok();
        }
      }
    }
    delay_ms(20);
  }
  is_associated = false;
  printf("cyw43455: association timed out\n");
  return kerr(KError::Fault);
}

/* ---- NetDevice ---- */
#if defined(DAVEOS_WIFID)
struct WlanDevice {
  KStatus transmit(std::span<const uint8_t> frame);
  uint8_t mac_[6]{};
};
#else
class WlanDevice final : public NetDevice {
 public:
  const char* name() const override { return "wlan0"; }
  void mac(uint8_t out[6]) const override { memcpy(out, mac_, 6); }
  KStatus transmit(std::span<const uint8_t> frame) override;

  uint8_t mac_[6]{};
};
#endif
WlanDevice* wlan;

KStatus WlanDevice::transmit(std::span<const uint8_t> frame) {
  if (frame.size() < 14 || frame.size() > 1518) {
    return kerr(KError::Inval);
  }
  if (!fw_loaded) {
    return kerr(KError::Again);
  }
#if !defined(DAVEOS_WIFID)
  if (fg_depth > 0 && scheduler.current != fg_owner) {
    return kerr(KError::Again);
  }

  IrqSave lock;
#endif
  uint16_t total =
      static_cast<uint16_t>(kSdpcmHdrLen + kBcdcHdrLen + frame.size());
  uint16_t padded = static_cast<uint16_t>((total + kBlockSize - 1) &
                                          ~(kBlockSize - 1));
  if (padded > kBufSize) {
    return kerr(KError::Inval);
  }
  memset(txbuf, 0, padded);
  /* HW length is the real frame; block padding rides outside it. */
  build_sdpcm(txbuf, total, kSdpcmData, sdpcm_seq++);
  /* BDC header: version, priority, flags2, data offset (4-byte words). */
  txbuf[kSdpcmHdrLen] = kBdcProtoVer2;
  memcpy(txbuf + kSdpcmHdrLen + kBcdcHdrLen, frame.data(), frame.size());

  return f2_write(txbuf, padded);
}

/* ---- WPA2-PSK supplicant ----
 * The firmware has no onboard supplicant ("idsup" is absent from "cap"), so
 * EAPOL-Key frames arrive on the data channel and the host runs the 4-way
 * and group-key handshakes (CCMP, key descriptor version 2). */
constexpr uint16_t kKeyInfoVerAesHmac = 2;
constexpr uint16_t kKeyInfoPairwise = 1u << 3;
constexpr uint16_t kKeyInfoAck = 1u << 7;
constexpr uint16_t kKeyInfoMic = 1u << 8;
constexpr uint16_t kKeyInfoSecure = 1u << 9;
constexpr uint16_t kKeyInfoEncData = 1u << 12;

/* EAPOL-Key frame offsets, from the start of the EAPOL header. */
constexpr size_t kEapolHdrLen = 4;
constexpr size_t kKeyFixedLen = 95; /* descriptor type .. key data length */
constexpr size_t kKeyInfoOff = 5;
constexpr size_t kKeyReplayOff = 9;
constexpr size_t kKeyNonceOff = 17;
constexpr size_t kKeyRscOff = 65;
constexpr size_t kKeyMicOff = 81;
constexpr size_t kKeyDataLenOff = 97;
constexpr size_t kKeyDataOff = 99;
constexpr size_t kEapolMax = 512;

struct Supplicant {
  bool active;
  bool ptk_ready;
  bool done;
  bool have_replay;
  uint8_t pmk[32];
  uint8_t ptk[48]; /* KCK | KEK | TK */
  uint8_t anonce[32];
  uint8_t snonce[32];
  uint8_t aa[6];
  uint8_t replay[8];
};
Supplicant sup;

void sup_begin(const char* ssid, const char* psk) {
  memset(&sup, 0, sizeof(sup));
  WpaCrypto::pbkdf2_sha1(reinterpret_cast<const uint8_t*>(psk), strlen(psk),
                         reinterpret_cast<const uint8_t*>(ssid), strlen(ssid),
                         4096, sup.pmk, sizeof(sup.pmk));
  sup.active = true;
}

bool sup_active() { return sup.active; }
bool sup_done() { return sup.done; }

void put_be16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v >> 8);
  p[1] = static_cast<uint8_t>(v);
}

uint16_t get_be16(const uint8_t* p) {
  return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

void derive_ptk() {
  const uint8_t* spa = wlan->mac_;
  bool aa_low = memcmp(sup.aa, spa, 6) < 0;
  bool an_low = memcmp(sup.anonce, sup.snonce, 32) < 0;
  uint8_t data[76];
  memcpy(data, aa_low ? sup.aa : spa, 6);
  memcpy(data + 6, aa_low ? spa : sup.aa, 6);
  memcpy(data + 12, an_low ? sup.anonce : sup.snonce, 32);
  memcpy(data + 44, an_low ? sup.snonce : sup.anonce, 32);
  WpaCrypto::prf_sha1(sup.pmk, sizeof(sup.pmk), "Pairwise key expansion",
                      data, sizeof(data), sup.ptk, sizeof(sup.ptk));
}

KStatus send_eapol_key(const uint8_t* replay, uint16_t key_info,
                       const uint8_t* nonce, const uint8_t* data,
                       uint16_t data_len) {
  uint8_t frame[14 + kEapolHdrLen + kKeyFixedLen + kRsnIeMax]{};
  if (data_len > kRsnIeMax) {
    return kerr(KError::Inval);
  }
  memcpy(frame, sup.aa, 6);
  memcpy(frame + 6, wlan->mac_, 6);
  frame[12] = 0x88;
  frame[13] = 0x8e;
  uint8_t* e = frame + 14;
  uint16_t body = static_cast<uint16_t>(kKeyFixedLen + data_len);
  e[0] = 1; /* 802.1X-2001 */
  e[1] = 3; /* EAPOL-Key */
  put_be16(e + 2, body);
  e[4] = 2; /* RSN key descriptor */
  put_be16(e + kKeyInfoOff, key_info);
  memcpy(e + kKeyReplayOff, replay, 8);
  if (nonce != nullptr) {
    memcpy(e + kKeyNonceOff, nonce, 32);
  }
  put_be16(e + kKeyDataLenOff, data_len);
  if (data_len > 0) {
    memcpy(e + kKeyDataOff, data, data_len);
  }
  uint8_t mic[20];
  WpaCrypto::hmac_sha1(sup.ptk, 16, e, kEapolHdrLen + body, mic);
  memcpy(e + kKeyMicOff, mic, 16);
  return wlan->transmit(
      std::span<const uint8_t>(frame, 14 + kEapolHdrLen + body));
}

/* brcmfmac: pairwise keys carry the peer address; group keys are primary
 * and carry the receive sequence counter from message 3. */
KStatus install_key(uint32_t index, const uint8_t* key, uint32_t len,
                    const uint8_t* ea, const uint8_t* rsc) {
  uint8_t k[kWsecKeyLen]{};
  if (len > 32) return kerr(KError::Inval);  // wsec_key.data[32]
  uint32_t flags = ea == nullptr ? kWsecKeyPrimary : 0u;
  memcpy(k + 0, &index, 4);
  memcpy(k + 4, &len, 4);
  memcpy(k + 8, key, len);
  memcpy(k + 112, &kCryptoAlgoAesCcm, 4);
  memcpy(k + 116, &flags, 4);
  if (rsc != nullptr) {
    uint32_t one = 1;
    uint32_t hi = static_cast<uint32_t>(rsc[2]) |
                  (static_cast<uint32_t>(rsc[3]) << 8) |
                  (static_cast<uint32_t>(rsc[4]) << 16) |
                  (static_cast<uint32_t>(rsc[5]) << 24);
    uint16_t lo = static_cast<uint16_t>(rsc[0] | (rsc[1] << 8));
    memcpy(k + 132, &one, 4);
    memcpy(k + 140, &hi, 4);
    memcpy(k + 144, &lo, 2);
  }
  if (ea != nullptr) {
    memcpy(k + 156, ea, 6);
  }
  auto status = iovar_set("wsec_key", k, sizeof(k));
#if defined(DAVEOS_WIFID)
  explicit_bzero(k, sizeof(k));
  explicit_bzero(txbuf, sizeof(txbuf));
  explicit_bzero(rxbuf, sizeof(rxbuf));
#endif
  return status;
}

void eapol_input(const uint8_t* eth, size_t len) {
  static uint8_t scratch[kEapolMax];
  static uint8_t kd[kEapolMax];
  if (!sup.active || len < 14 + kEapolHdrLen + kKeyFixedLen) {
    return;
  }
  const uint8_t* e = eth + 14;
  if (e[1] != 3 || e[4] != 2) {
    return; /* not an RSN EAPOL-Key frame */
  }
  size_t elen = kEapolHdrLen + get_be16(e + 2);
  uint16_t info = get_be16(e + kKeyInfoOff);
  uint16_t data_len = get_be16(e + kKeyDataLenOff);
  if (elen > len - 14 || elen > kEapolMax ||
      kKeyDataOff + data_len > elen) {
    return;
  }
  if ((info & 7u) != kKeyInfoVerAesHmac) {
    printf("cyw43455: wpa key descriptor version %u unsupported\n",
           info & 7u);
    return;
  }

  if ((info & kKeyInfoPairwise) != 0 && (info & kKeyInfoAck) != 0 &&
      (info & kKeyInfoMic) == 0) {
    /* Message 1: ANonce in, SNonce and our RSN IE out. */
    memcpy(sup.aa, eth + 6, 6);
    memcpy(sup.anonce, e + kKeyNonceOff, 32);
    uint8_t replay[8];
    memcpy(replay, e + kKeyReplayOff, 8);
    /* |e| points into rxbuf, which the ioctl below reuses. */
#if defined(DAVEOS_WIFID)
    if (getrandom(sup.snonce, sizeof(sup.snonce), 0) != sizeof(sup.snonce)) {
      explicit_bzero(&sup, sizeof(sup));
      is_associated = false;
      return;
    }
#else
    Random::fill(sup.snonce, sizeof(sup.snonce));
#endif
    derive_ptk();
    sup.ptk_ready = true;
    uint8_t ie[kRsnIeMax];
    size_t ie_len = fetch_assoc_rsn_ie(ie);
    if (ie_len == 0) {
      memcpy(ie, kRsnIe, sizeof(kRsnIe));
      ie_len = sizeof(kRsnIe);
    }
    if (auto st = send_eapol_key(
            replay, kKeyInfoVerAesHmac | kKeyInfoPairwise | kKeyInfoMic,
            sup.snonce, ie, static_cast<uint16_t>(ie_len));
        !st) {
      printf("cyw43455: wpa 2/4 send failed\n");
      return;
    }
    printf("cyw43455: wpa 1/4 -> 2/4\n");
    return;
  }
  if (!sup.ptk_ready || (info & kKeyInfoMic) == 0) {
    return;
  }

  memcpy(scratch, e, elen);
  memset(scratch + kKeyMicOff, 0, 16);
  uint8_t mic[20];
  WpaCrypto::hmac_sha1(sup.ptk, 16, scratch, elen, mic);
  if (memcmp(mic, e + kKeyMicOff, 16) != 0) {
    printf("cyw43455: wpa MIC mismatch (wrong passphrase?)\n");
    return;
  }
  if (sup.have_replay && memcmp(e + kKeyReplayOff, sup.replay, 8) <= 0) {
    return;
  }
  memcpy(sup.replay, e + kKeyReplayOff, 8);
  sup.have_replay = true;

  // Key installation reuses rxbuf. Keep reading the RSC and replay counter
  // from the frame copy, not the firmware's ioctl response.
  e = scratch;
#if defined(DAVEOS_WIFID)
  struct ClearKeyData {
    ~ClearKeyData() { explicit_bzero(kd, sizeof(kd)); }
  } clear_key_data;
#endif
  size_t kd_len = 0;
  if ((info & kKeyInfoEncData) != 0) {
    if (data_len < 24 || (data_len % 8) != 0 ||
        !WpaCrypto::aes_unwrap(sup.ptk + 16, e + kKeyDataOff, data_len, kd)) {
      printf("cyw43455: wpa key data unwrap failed\n");
      return;
    }
    kd_len = data_len - 8u;
  }

  /* GTK KDE: dd len 00-0f-ac 01, key-id byte, reserved byte, key. */
  const uint8_t* gtk = nullptr;
  uint32_t gtk_len = 0;
  uint32_t gtk_idx = 0;
  for (size_t p = 0; p + 2 <= kd_len;) {
    uint8_t id = kd[p];
    uint8_t l = kd[p + 1];
    if (id == 0xdd && l == 0) {
      break; /* padding */
    }
    if (p + 2 + l > kd_len) {
      break;
    }
    if (id == 0xdd && l > 6 && kd[p + 2] == 0x00 && kd[p + 3] == 0x0f &&
        kd[p + 4] == 0xac && kd[p + 5] == 0x01) {
      gtk_idx = kd[p + 6] & 3u;
      gtk = kd + p + 8;
      gtk_len = l - 6u;
    }
    p += 2u + l;
  }

  if ((info & kKeyInfoPairwise) != 0) {
    /* Message 3: confirm, then install the pairwise and group keys. */
    if (memcmp(e + kKeyNonceOff, sup.anonce, 32) != 0) {
      printf("cyw43455: wpa 3/4 ANonce mismatch\n");
      return;
    }
    (void)send_eapol_key(e + kKeyReplayOff,
                         kKeyInfoVerAesHmac | kKeyInfoPairwise | kKeyInfoMic |
                             kKeyInfoSecure,
                         nullptr, nullptr, 0);
    if (auto st = install_key(0, sup.ptk + 32, 16, sup.aa, nullptr); !st) {
      printf("cyw43455: pairwise key install failed\n");
      return;
    }
    if (gtk != nullptr) {
      if (auto st = install_key(gtk_idx, gtk, gtk_len, nullptr,
                                e + kKeyRscOff);
          !st) {
        printf("cyw43455: group key install failed\n");
        return;
      }
    }
    sup.done = true;
    printf("cyw43455: wpa 3/4 -> 4/4, keys installed (gtk %u)\n", gtk_idx);
  } else if (gtk != nullptr) {
    /* Group key handshake 1/2 (rekey). */
    (void)install_key(gtk_idx, gtk, gtk_len, nullptr, e + kKeyRscOff);
    (void)send_eapol_key(e + kKeyReplayOff,
                         kKeyInfoVerAesHmac | kKeyInfoMic | kKeyInfoSecure,
                         nullptr, nullptr, 0);
    printf("cyw43455: wpa group rekey (gtk %u)\n", gtk_idx);
  }
}

/* ---- RX polling ---- */
void drain_rx(bool regular_poll) {
  if (!fw_loaded || wlan == nullptr) {
    return;
  }
  if (!f2_data_pending()) {
    return;
  }
  for (unsigned n = 0; n < 16; n++) {
    // f2_read_frame fills every byte it reports. A leased tail never
    // touches the rest of the scratch buffer.
    uint16_t frame_len = 0;
    if (auto st = f2_read_frame(rxbuf, frame_len, regular_poll); !st) {
      break;
    }
    if (frame_len < kSdpcmHdrLen + kBcdcHdrLen) {
      continue;
    }
    uint8_t channel = rxbuf[5] & 0x0fu;
    uint8_t data_off = rxbuf[7];
    if (data_off < kSdpcmHdrLen || data_off + kBcdcHdrLen > frame_len) {
      continue;
    }
    if (channel == kSdpcmData) {
      /* BDC data frame → Ethernet; data offset counts 4-byte words. */
      uint32_t eth_off = data_off + kBcdcHdrLen + rxbuf[data_off + 3] * 4u;
      if (eth_off + 14 <= frame_len) {
        uint16_t eth_len = static_cast<uint16_t>(frame_len - eth_off);
        const uint8_t* eth = rxbuf + eth_off;
        if (eth[12] == 0x88 && eth[13] == 0x8e) {
          eapol_input(eth, eth_len);
        } else {
#if defined(DAVEOS_WIFID)
          if (is_associated) wifi_receive(eth, eth_len);
#else
          Ipv4::input(wlan, std::span<const uint8_t>(eth, eth_len));
#endif
        }
      }
    }
    /* Control / event frames are consumed silently. */
  }
}

/* Send the CLM blob through "clmload" in chunks, then check
 * "clmload_status". */
void upload_clm(const uint8_t* blob, size_t len) {
  static uint8_t chunk[12 + kClmChunk];
  for (size_t off = 0; off < len; off += kClmChunk) {
    size_t n = len - off < kClmChunk ? len - off : kClmChunk;
    uint16_t flag = kDloadHandlerVer;
    if (off == 0) {
      flag |= kDloadBegin;
    }
    if (off + n == len) {
      flag |= kDloadEnd;
    }
    uint32_t n32 = static_cast<uint32_t>(n);
    uint32_t crc = 0;
    memcpy(chunk + 0, &flag, 2);
    memcpy(chunk + 2, &kDloadTypeClm, 2);
    memcpy(chunk + 4, &n32, 4);
    memcpy(chunk + 8, &crc, 4);
    memcpy(chunk + 12, blob + off, n);
    if (auto st = iovar_set("clmload", chunk, static_cast<uint16_t>(12 + n));
        !st) {
      printf("cyw43455: clmload failed at %zu\n", off);
      return;
    }
  }
  uint32_t status = 0xffffffffu;
  (void)ioctl(kWlcGetVar, false, "clmload_status", 15, &status,
              sizeof(status));
  printf("cyw43455: CLM %zu bytes loaded (status %u)\n", len, status);
}

/* Read the MAC from the firmware via "cur_etheraddr" iovar. */
bool read_mac(uint8_t (&out)[6]) {
  uint8_t buf[32]{};
  size_t nlen = strlen("cur_etheraddr") + 1;
  memset(buf, 0, sizeof(buf));
  memcpy(buf, "cur_etheraddr", nlen);
  uint8_t resp[6]{};
  if (auto st = ioctl(kWlcGetVar, false, buf, static_cast<uint16_t>(nlen),
                      resp, 6); !st) {
    return false;
  }
  memcpy(out, resp, 6);
  return true;
}

}  // namespace

namespace Cyw43455 {

int init() {
  chip_up = false;
  fw_loaded = false;
  is_associated = false;
  sdpcm_seq = 0;
  sdpcm_reqid = 1;
  current_window = ~0u;
  next_poll_ns = 0;
  wlan = nullptr;

  printf("cyw43455: init\n");

  /* Probe the SDIO bus. */
  if (SdioBus::probe() != 0) {
    printf("cyw43455: SDIO bus probe failed\n");
    return -1;
  }

  /* Enable F1 (backplane) and set block size. */
  if (auto st = SdioBus::enable_function(1); !st) {
    printf("cyw43455: enable F1 failed\n");
    return -1;
  }
  if (auto st = SdioBus::set_block_size(1, kBlockSize); !st) {
    printf("cyw43455: set F1 block size failed\n");
    return -1;
  }
  if (auto st = SdioBus::set_block_size(2, kBlockSize); !st) {
    printf("cyw43455: set F2 block size failed\n");
    return -1;
  }

  if (!verify_chip() || !scan_cores()) {
    return -1;
  }
  chip_up = true;

  /* Download FW into TCM, release CR4, enable F2. */
  fw_loaded = download_firmware();
  if (!fw_loaded) {
    printf("cyw43455: running without firmware (limited)\n");
    return 0;
  }

#if defined(DAVEOS_WIFID)
  static WlanDevice device;
  wlan = &device;
#else
  /* Register wlan0 before any ioctl so /sys/class/net and ifconfig see it
   * even if the SDPCM path is still coming up. */
  auto dev = std::unique_ptr<WlanDevice>(new (std::nothrow) WlanDevice{});
  if (!dev) {
    return -1;
  }
  /* Locally-administered placeholder until cur_etheraddr succeeds. */
  dev->mac_[0] = 0xb8;
  dev->mac_[1] = 0x27;
  dev->mac_[2] = 0xeb;
  dev->mac_[3] = 0x01;
  dev->mac_[4] = 0x02;
  dev->mac_[5] = 0x03;
  wlan = dev.get();
  if (kfailed(NetRegistry::add(std::move(dev)))) {
    printf("cyw43455: NetRegistry add failed\n");
    wlan = nullptr;
    return -1;
  }
#endif

  /* Firmware needs a beat after F2 before SDPCM ioctls. */
  delay_ms(50);

  /* Regulatory data goes in while the interface is down, as brcmfmac's
   * preinit does. */
  constexpr size_t kClmMax = 64u * 1024u;
  uint8_t* clm = new (std::nothrow) uint8_t[kClmMax];
  if (clm != nullptr) {
    size_t clen = load_vfs_file(kFwClm, clm, kClmMax);
    if (clen > 0) {
      upload_clm(clm, clen);
    } else {
      printf("cyw43455: no CLM blob\n");
    }
    delete[] clm;
  }

  /* Firmware gloms a receive burst into one SDPCM frame. A TLS flight is
   * larger than the 2KB buffer, and a short read desynchronizes F2. HTTP
   * stays one small frame, so it never hits this. */
  if (auto st = iovar_set_u32("bus:rxglom", 0); !st) {
    printf("cyw43455: bus:rxglom=0 failed\n");
  }
  if (auto st = ioctl(kWlcUp, true, nullptr, 0, nullptr, 0); !st) {
    printf("cyw43455: WLC_UP failed (will retry at join)\n");
  }
  if (!read_mac(wlan->mac_)) {
#if defined(DAVEOS_WIFID)
    printf("cyw43455: cannot read MAC; wlan0 unavailable\n");
    wlan = nullptr;
    return -1;
#else
    printf("cyw43455: cannot read MAC; using default\n");
#endif
  }
  {
    static uint8_t text[256];
    memset(text, 0, sizeof(text));
    if (ioctl(kWlcGetVar, false, "ver", 4, text, sizeof(text) - 1)) {
      printf("cyw43455: %s", reinterpret_cast<char*>(text));
    }
  }
  printf("cyw43455: wlan0 %02x:%02x:%02x:%02x:%02x:%02x\n",
         wlan->mac_[0], wlan->mac_[1], wlan->mac_[2],
         wlan->mac_[3], wlan->mac_[4], wlan->mac_[5]);

  /* Association is left to /sbin/wifi (FlightDirector) so boot is not
   * blocked on a 15s join poll. Credentials stay in /etc/wifi.conf. */
  printf("cyw43455: init ok (join via /sbin/wifi)\n");
  return 0;
}

KStatus join_wpa2(const char* ssid, const char* psk) {
  if (!fw_loaded || wlan == nullptr) {
    return kerr(KError::Nxio);
  }
  if (ssid == nullptr || psk == nullptr) {
    return kerr(KError::Inval);
  }
  auto status = do_join_wpa2(ssid, psk);
#if defined(DAVEOS_WIFID)
  // Keep live supplicant state only for an associated station (rekey).
  if (!status) explicit_bzero(&sup, sizeof(sup));
#endif
  return status;
}

bool associated() { return is_associated; }

#if defined(DAVEOS_WIFID)
const uint8_t* mac() { return wlan ? wlan->mac_ : nullptr; }

KStatus transmit(std::span<const uint8_t> frame) {
  if (!is_associated || !wlan) return kerr(KError::Again);
  return wlan->transmit(frame);
}

void service() {
  if (!is_associated) return;
  const uint64_t now_ns = monotonic_ns();
#else
void service(uint64_t now_ns) {
  if (!fw_loaded || wlan == nullptr || fg_depth > 0) {
    return;
  }
#endif
  if (now_ns < next_poll_ns) {
    return;
  }
  next_poll_ns = now_ns + 10000000; /* 10 ms */
  drain_rx(/*regular_poll=*/true);
}

}  // namespace Cyw43455

#else /* !DAVEOS_BOARD_RPI4 */

namespace Cyw43455 {
int init() { return -1; }
KStatus join_wpa2(const char*, const char*) { return kerr(KError::Nxio); }
bool associated() { return false; }
void service(uint64_t) {}
}  // namespace Cyw43455

#endif /* DAVEOS_BOARD_RPI4 */
