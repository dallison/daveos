/* BCM2711 mmcnr SDIO host — CYW43455 WiFi on GPIO34-39 (ALT3). */
#include "sdio_bus.h"

#include "board.h"

#if defined(DAVEOS_BOARD_RPI4)

#include "cpu.h"
#include "irqsave.h"
#include "timer.h"

#include <stdio.h>
#include <string.h>

namespace {

/* ---- SDHCI register offsets (same layout as sdhci.cc) ---- */
constexpr uint32_t kSdmaAddr = 0x00;
constexpr uint32_t kBlkSize = 0x04;
constexpr uint32_t kArg = 0x08;
constexpr uint32_t kXferMode = 0x0c;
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

constexpr uint32_t kPresentCmdInhibit = 1u << 0;
constexpr uint32_t kPresentDatInhibit = 1u << 1;
constexpr uint32_t kPresentBufRead = 1u << 11;
constexpr uint32_t kPresentBufWrite = 1u << 10;

constexpr uint8_t kPowerOn = 0x01;
constexpr uint8_t kPower330 = 0x0e;
constexpr uint8_t kHostCtrl4Bit = 1u << 1;

constexpr uint16_t kClockIntEn = 1u << 0;
constexpr uint16_t kClockStable = 1u << 1;
constexpr uint16_t kClockCardEn = 1u << 2;

constexpr uint8_t kResetAll = 1u << 0;
constexpr uint8_t kResetCmd = 1u << 1;
constexpr uint8_t kResetDat = 1u << 2;

constexpr uint32_t kIntCmd = 1u << 0;
constexpr uint32_t kIntXfer = 1u << 1;
constexpr uint32_t kIntBufWrite = 1u << 4;
constexpr uint32_t kIntBufRead = 1u << 5;
constexpr uint32_t kIntError = 1u << 15;

constexpr uint16_t kCmdRespNone = 0;
constexpr uint16_t kCmdResp48 = 2u << 0;
constexpr uint16_t kCmdResp48b = 3u << 0;
constexpr uint16_t kCmdCrc = 1u << 3;
constexpr uint16_t kCmdIndex = 1u << 4;
constexpr uint16_t kCmdData = 1u << 5;

constexpr uint16_t kXferBlkCountEn = 1u << 1;
constexpr uint16_t kXferRead = 1u << 4;

/* BCM2711 mmcnr base clock (firmware sets ~200 MHz). */
constexpr uint32_t kBaseClockHz = 200000000u;

/* CCCR addresses (SD spec). */
constexpr uint32_t kCccrIoEnable = 0x02;
constexpr uint32_t kCccrIoReady = 0x03;
constexpr uint32_t kCccrBusIface = 0x07;

/* ---- MMIO helpers (32-bit only, same as sdhci.cc) ---- */
uintptr_t base;
uint16_t rca;
uint16_t block_sizes[8];
bool ready;

void delay_us(uint32_t us) {
  const uint64_t ticks = (timer.freq() * us + 999999u) / 1000000u;
  const uint64_t start = timer.count();
  while (timer.count() - start < ticks) {
  }
}

uint32_t read32(uint32_t off) {
  return *reinterpret_cast<volatile uint32_t*>(base + off);
}

void write32(uint32_t off, uint32_t val) {
  *reinterpret_cast<volatile uint32_t*>(base + off) = val;
  if (off != kBufData) {
    delay_us(1);
  }
}

uint16_t read16(uint32_t off) {
  uint32_t word = read32(off & ~3u);
  return static_cast<uint16_t>(word >> ((off & 2u) * 8u));
}

void write16(uint32_t off, uint16_t val) {
  uint32_t aligned = off & ~3u;
  uint32_t shift = (off & 2u) * 8u;
  uint32_t word = read32(aligned);
  word = (word & ~(uint32_t{0xffffu} << shift)) |
         (static_cast<uint32_t>(val) << shift);
  write32(aligned, word);
}

uint8_t read8(uint32_t off) {
  uint32_t word = read32(off & ~3u);
  return static_cast<uint8_t>(word >> ((off & 3u) * 8u));
}

void write8(uint32_t off, uint8_t val) {
  uint32_t aligned = off & ~3u;
  uint32_t shift = (off & 3u) * 8u;
  uint32_t word = read32(aligned);
  word = (word & ~(uint32_t{0xffu} << shift)) |
         (static_cast<uint32_t>(val) << shift);
  write32(aligned, word);
}

/* ---- Low-level SDHCI helpers ---- */
KStatus soft_reset(uint8_t mask) {
  write8(kSwReset, mask);
  for (int i = 0; i < 20000; i++) {
    if ((read8(kSwReset) & mask) == 0) {
      return kok();
    }
    delay_us(5);
  }
  return kerr(KError::Fault);
}

KStatus set_clock(uint32_t hz) {
  write16(kClock, 0);
  uint32_t div = 1;
  if (hz < kBaseClockHz) {
    div = (kBaseClockHz + 2u * hz - 1u) / (2u * hz);
    if (div == 0) {
      div = 1;
    }
  } else {
    div = 0;
  }
  uint16_t clk = static_cast<uint16_t>(((div & 0xffu) << 8) |
                                       (((div >> 8) & 3u) << 6) | kClockIntEn);
  write16(kClock, clk);
  for (int i = 0; i < 20000; i++) {
    if ((read16(kClock) & kClockStable) != 0) {
      write16(kClock, static_cast<uint16_t>(clk | kClockCardEn));
      return kok();
    }
    delay_us(5);
  }
  return kerr(KError::Fault);
}

KStatus wait_inhibit() {
  for (int i = 0; i < 20000; i++) {
    uint32_t st = read32(kPresent);
    if ((st & (kPresentCmdInhibit | kPresentDatInhibit)) == 0) {
      return kok();
    }
    delay_us(5);
  }
  return kerr(KError::Fault);
}

/* Send an SD/SDIO command. For CMD52/CMD53 resp_type must be R5 (48-bit). */
KStatus send_cmd(uint32_t cmd_idx, uint32_t arg, uint32_t* resp,
                 uint16_t xfer_mode, bool data) {
  if (auto st = wait_inhibit(); !st) {
    return st;
  }
  write32(kIntStat, 0xffffffffu);
  write32(kArg, arg);

  uint16_t flags = kCmdResp48 | kCmdCrc | kCmdIndex;
  if (cmd_idx == 0) {
    flags = kCmdRespNone;
  } else if (cmd_idx == 5) {
    flags = kCmdResp48; /* R4: no CRC/index */
  } else if (cmd_idx == 7) {
    flags = kCmdResp48b | kCmdCrc | kCmdIndex;
  }
  if (data) {
    flags = static_cast<uint16_t>(flags | kCmdData);
  }
  uint16_t cmd = static_cast<uint16_t>((cmd_idx << 8) | flags);
  write32(kXferMode, static_cast<uint32_t>(xfer_mode) |
                         (static_cast<uint32_t>(cmd) << 16));

  for (int i = 0; i < 50000; i++) {
    uint32_t st = read32(kIntStat);
    if ((st & kIntError) != 0) {
      write32(kIntStat, st);
      (void)soft_reset(kResetCmd);
      (void)soft_reset(kResetDat);
      return kerr(KError::Fault);
    }
    if ((st & kIntCmd) != 0) {
      write32(kIntStat, kIntCmd);
      if (resp != nullptr) {
        resp[0] = read32(kResp0);
      }
      return kok();
    }
    delay_us(2);
  }
  return kerr(KError::Fault);
}

/* PIO data transfer for CMD53. */
KStatus transfer_pio_read(uint32_t words, uint32_t* out) {
  for (int i = 0; i < 100000; i++) {
    uint32_t st = read32(kIntStat);
    if ((st & kIntError) != 0) {
      write32(kIntStat, st);
      return kerr(KError::Fault);
    }
    if ((st & kIntBufRead) != 0) {
      write32(kIntStat, kIntBufRead);
      break;
    }
    delay_us(2);
    if (i == 99999) {
      return kerr(KError::Fault);
    }
  }
  for (uint32_t w = 0; w < words; w++) {
    out[w] = read32(kBufData);
  }
  /* Wait for transfer complete. */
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
    delay_us(2);
  }
  return kerr(KError::Fault);
}

KStatus transfer_pio_write(uint32_t words, const uint32_t* in) {
  for (int i = 0; i < 100000; i++) {
    uint32_t st = read32(kIntStat);
    if ((st & kIntError) != 0) {
      write32(kIntStat, st);
      return kerr(KError::Fault);
    }
    if ((st & kIntBufWrite) != 0) {
      write32(kIntStat, kIntBufWrite);
      break;
    }
    delay_us(2);
    if (i == 99999) {
      return kerr(KError::Fault);
    }
  }
  for (uint32_t w = 0; w < words; w++) {
    write32(kBufData, in[w]);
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
    delay_us(2);
  }
  return kerr(KError::Fault);
}

/* ---- GPIO setup for SDIO (GPIO34-39 → ALT3 = function 7) ---- */
void gpio_setup() {
  volatile uint32_t* gpio =
      reinterpret_cast<volatile uint32_t*>(BOARD_GPIO_BASE);
  /* GPFSEL3 covers GPIO30-39: bits [29:12] = GPIO34-39, 3 bits each.
   * ALT3 = 0b111 (function select value 7). */
  uint32_t fsel3 = gpio[3];
  for (unsigned pin = 34; pin <= 39; pin++) {
    unsigned shift = (pin - 30) * 3;
    fsel3 &= ~(7u << shift);
    fsel3 |= 7u << shift;
  }
  gpio[3] = fsel3;

  /* Pull-ups on DAT0-3 and CMD (GPIO34-38), no pull on CLK (GPIO39). */
  /* BCM2711 uses GPIO_PUP_PDN_CNTRL_REG[0..3] at offset 0xe4.
   * Each pin uses 2 bits: 0=none, 1=up, 2=down. Reg1 covers GPIO16-31,
   * Reg2 covers GPIO32-47. */
  volatile uint32_t* pup = reinterpret_cast<volatile uint32_t*>(
      BOARD_GPIO_BASE + 0xe4);
  uint32_t reg2 = pup[2];
  for (unsigned pin = 34; pin <= 38; pin++) {
    unsigned shift = (pin - 32) * 2;
    reg2 &= ~(3u << shift);
    reg2 |= 1u << shift; /* pull-up */
  }
  /* GPIO39 (CLK): no pull. */
  reg2 &= ~(3u << ((39 - 32) * 2));
  pup[2] = reg2;
  delay_us(150);
}

}  // namespace

namespace SdioBus {

int probe() {
  base = BOARD_SDIO_BASE;
  ready = false;
  memset(block_sizes, 0, sizeof(block_sizes));

  printf("sdio: probe base=%lx\n", (unsigned long)BOARD_SDIO_BASE_PHYS);
  gpio_setup();

  /* Assert WL_REG_ON via the firmware GPIO expander (pin 1). Without this
   * the CYW43455 stays in reset and CMD5 never finds a card. */
  {
    /* Property mailbox @ 0xfe00b880, channel 8. Expander pin 1 = WL_REG_ON. */
    constexpr uintptr_t kMboxBase = KERNEL_VA_BASE + UINT64_C(0xfe00b880);
    alignas(16) static uint32_t msg[8];
    msg[0] = 32;
    msg[1] = 0;
    msg[2] = 0x00038041; /* SET_GPIO_STATE */
    msg[3] = 8;
    msg[4] = 0;
    msg[5] = 1;
    msg[6] = 1;
    msg[7] = 0;
    uint32_t pa = static_cast<uint32_t>(
        virt_to_phys(reinterpret_cast<uintptr_t>(msg)));
    for (int i = 0; i < 100000; ++i) {
      if ((*reinterpret_cast<volatile uint32_t*>(kMboxBase + 0x18) &
           (1u << 31)) == 0) {
        break;
      }
    }
    *reinterpret_cast<volatile uint32_t*>(kMboxBase + 0x20) =
        (pa & ~0xfu) | 8u;
    for (int i = 0; i < 100000; ++i) {
      if ((*reinterpret_cast<volatile uint32_t*>(kMboxBase + 0x18) &
           (1u << 30)) == 0) {
        (void)*reinterpret_cast<volatile uint32_t*>(kMboxBase + 0x00);
        break;
      }
    }
    delay_us(150000);
    printf("sdio: WL_ON asserted via mailbox\n");
  }

  /* Power on and reset the SDHCI controller. */
  write8(kPower, static_cast<uint8_t>(kPowerOn | kPower330));
  delay_us(1000);
  if (auto st = set_clock(400000); !st) {
    printf("sdio: pre-reset clock failed\n");
    return -1;
  }
  if (auto st = soft_reset(kResetAll); !st) {
    printf("sdio: reset failed\n");
    return -1;
  }
  write8(kPower, static_cast<uint8_t>(kPowerOn | kPower330));
  delay_us(1000);
  write8(kTimeout, 0x0e);
  write8(kHostCtrl, 0);
  write32(kIntEnable, 0xffffffffu);
  write32(kSigEnable, 0);

  if (auto st = set_clock(400000); !st) {
    printf("sdio: clock 400k failed\n");
    return -1;
  }
  delay_us(2000);

  /* CMD0: GO_IDLE_STATE */
  uint32_t resp = 0;
  if (auto st = send_cmd(0, 0, nullptr, 0, false); !st) {
    printf("sdio: CMD0 failed\n");
    return -1;
  }
  delay_us(1000);

  /* CMD5: IO_SEND_OP_COND — probe for SDIO card. */
  bool found = false;
  for (int i = 0; i < 100; i++) {
    if (auto st = send_cmd(5, 0x00200000, &resp, 0, false); !st) {
      if (i == 0) {
        printf("sdio: CMD5 failed; no SDIO device\n");
        return -1;
      }
      delay_us(10000);
      continue;
    }
    if ((resp & (1u << 31)) != 0) {
      found = true;
      break;
    }
    delay_us(10000);
  }
  if (!found) {
    printf("sdio: SDIO device not ready\n");
    return -1;
  }
  unsigned num_funcs = (resp >> 28) & 7u;
  printf("sdio: CMD5 ok, %u function(s), OCR=%08x\n", num_funcs, resp);

  /* CMD3: SET_RELATIVE_ADDR */
  if (auto st = send_cmd(3, 0, &resp, 0, false); !st) {
    printf("sdio: CMD3 failed\n");
    return -1;
  }
  rca = static_cast<uint16_t>(resp >> 16);
  printf("sdio: RCA=%04x\n", rca);

  /* CMD7: SELECT_CARD */
  if (auto st = send_cmd(7, static_cast<uint32_t>(rca) << 16, &resp, 0,
                         false); !st) {
    printf("sdio: CMD7 failed\n");
    return -1;
  }

  /* Switch to 4-bit bus: set CCCR Bus Interface Control. */
  auto bus = cmd52_read(0, kCccrBusIface);
  if (bus) {
    uint8_t val = static_cast<uint8_t>((*bus & ~3u) | 2u); /* 4-bit */
    (void)cmd52_write(0, kCccrBusIface, val);
  }
  write8(kHostCtrl, kHostCtrl4Bit);

  /* Raise clock to 25 MHz. */
  if (auto st = set_clock(25000000); !st) {
    printf("sdio: clock 25M failed; staying at 400k\n");
  }

  ready = true;
  printf("sdio: bus ready, 4-bit @ 25 MHz\n");
  return 0;
}

KResult<uint8_t> cmd52_read(uint8_t func, uint32_t addr) {
  IrqSave lock;
  /* CMD52 arg: R/W=0, func, raw=0, addr, data=0 */
  uint32_t arg = (static_cast<uint32_t>(func & 7) << 28) |
                 ((addr & 0x1ffffu) << 9);
  uint32_t resp = 0;
  if (auto st = send_cmd(52, arg, &resp, 0, false); !st) {
    return kerr_t<uint8_t>(KError::Fault);
  }
  if ((resp & 0xcb00u) != 0) {
    return kerr_t<uint8_t>(KError::Fault);
  }
  return static_cast<uint8_t>(resp & 0xff);
}

KStatus cmd52_write(uint8_t func, uint32_t addr, uint8_t val) {
  IrqSave lock;
  /* CMD52 arg: R/W=1, func, raw=0, addr, data */
  uint32_t arg = (1u << 31) | (static_cast<uint32_t>(func & 7) << 28) |
                 ((addr & 0x1ffffu) << 9) | val;
  uint32_t resp = 0;
  if (auto st = send_cmd(52, arg, &resp, 0, false); !st) {
    return st;
  }
  if ((resp & 0xcb00u) != 0) {
    return kerr(KError::Fault);
  }
  return kok();
}

KStatus cmd53_read(uint8_t func, uint32_t addr, void* buf, uint32_t len,
                   bool block) {
  if (len == 0 || buf == nullptr) {
    return kerr(KError::Inval);
  }
  IrqSave lock;
  uint32_t count = len;
  uint32_t transfer_bytes = len;
  if (block) {
    uint16_t bs = block_sizes[func & 7];
    if (bs == 0) {
      return kerr(KError::Inval);
    }
    count = len / bs;
    transfer_bytes = count * bs;
  }
  /* CMD53 arg: R/W=0, func, block mode, op=1 (inc), addr, count */
  uint32_t arg = (static_cast<uint32_t>(func & 7) << 28) |
                 (block ? (1u << 27) : 0u) | (1u << 26) |
                 ((addr & 0x1ffffu) << 9) | (count & 0x1ffu);

  /* Set up block size + count register. */
  uint32_t blk_reg;
  if (block) {
    blk_reg = block_sizes[func & 7] | (count << 16);
  } else {
    blk_reg = transfer_bytes | (1u << 16);
  }
  write32(kBlkSize, blk_reg);

  uint16_t mode = kXferRead;
  if (block) {
    mode = static_cast<uint16_t>(mode | kXferBlkCountEn);
  }

  uint32_t resp = 0;
  if (auto st = send_cmd(53, arg, &resp, mode, true); !st) {
    return st;
  }
  if ((resp & 0xcb00u) != 0) {
    return kerr(KError::Fault);
  }

  /* PIO read. Pad to whole words. */
  uint32_t words = (transfer_bytes + 3u) / 4u;
  uint32_t tmp[256];
  uint32_t* dst = reinterpret_cast<uint32_t*>(buf);
  bool aligned = ((reinterpret_cast<uintptr_t>(buf) & 3u) == 0) &&
                 (transfer_bytes % 4 == 0);
  if (auto st = transfer_pio_read(words, aligned ? dst : tmp); !st) {
    return st;
  }
  if (!aligned) {
    memcpy(buf, tmp, transfer_bytes);
  }
  return kok();
}

KStatus cmd53_write(uint8_t func, uint32_t addr, const void* buf,
                    uint32_t len, bool block) {
  if (len == 0 || buf == nullptr) {
    return kerr(KError::Inval);
  }
  IrqSave lock;
  uint32_t count = len;
  uint32_t transfer_bytes = len;
  if (block) {
    uint16_t bs = block_sizes[func & 7];
    if (bs == 0) {
      return kerr(KError::Inval);
    }
    count = len / bs;
    transfer_bytes = count * bs;
  }
  uint32_t arg = (1u << 31) | (static_cast<uint32_t>(func & 7) << 28) |
                 (block ? (1u << 27) : 0u) | (1u << 26) |
                 ((addr & 0x1ffffu) << 9) | (count & 0x1ffu);

  uint32_t blk_reg;
  if (block) {
    blk_reg = block_sizes[func & 7] | (count << 16);
  } else {
    blk_reg = transfer_bytes | (1u << 16);
  }
  write32(kBlkSize, blk_reg);

  uint16_t mode = 0;
  if (block) {
    mode = kXferBlkCountEn;
  }

  uint32_t resp = 0;
  if (auto st = send_cmd(53, arg, &resp, mode, true); !st) {
    return st;
  }
  if ((resp & 0xcb00u) != 0) {
    return kerr(KError::Fault);
  }

  uint32_t words = (transfer_bytes + 3u) / 4u;
  uint32_t tmp[256];
  const uint32_t* src = reinterpret_cast<const uint32_t*>(buf);
  bool aligned = ((reinterpret_cast<uintptr_t>(buf) & 3u) == 0) &&
                 (transfer_bytes % 4 == 0);
  if (!aligned) {
    memset(tmp, 0, sizeof(tmp));
    memcpy(tmp, buf, transfer_bytes);
    src = tmp;
  }
  return transfer_pio_write(words, src);
}

KStatus enable_function(uint8_t func) {
  auto cur = cmd52_read(0, kCccrIoEnable);
  if (!cur) {
    return kerr(KError::Fault);
  }
  uint8_t enable = static_cast<uint8_t>(*cur | (1u << func));
  if (auto st = cmd52_write(0, kCccrIoEnable, enable); !st) {
    return st;
  }
  for (int i = 0; i < 1000; i++) {
    auto rdy = cmd52_read(0, kCccrIoReady);
    if (rdy && (*rdy & (1u << func)) != 0) {
      printf("sdio: function %u enabled\n", func);
      return kok();
    }
    delay_us(1000);
  }
  printf("sdio: function %u enable timeout\n", func);
  return kerr(KError::Fault);
}

KStatus set_block_size(uint8_t func, uint16_t size) {
  /* FBR block size is at 0x100*func + 0x10 (lo) and +0x11 (hi). */
  uint32_t fbr = static_cast<uint32_t>(func) * 0x100u;
  if (auto st = cmd52_write(0, fbr + 0x10, static_cast<uint8_t>(size));
      !st) {
    return st;
  }
  if (auto st = cmd52_write(0, fbr + 0x11, static_cast<uint8_t>(size >> 8));
      !st) {
    return st;
  }
  block_sizes[func & 7] = size;
  printf("sdio: func %u block size = %u\n", func, size);
  return kok();
}

}  // namespace SdioBus

#else /* !DAVEOS_BOARD_RPI4 */

namespace SdioBus {
int probe() { return -1; }
KResult<uint8_t> cmd52_read(uint8_t, uint32_t) {
  return kerr_t<uint8_t>(KError::Nxio);
}
KStatus cmd52_write(uint8_t, uint32_t, uint8_t) {
  return kerr(KError::Nxio);
}
KStatus cmd53_read(uint8_t, uint32_t, void*, uint32_t, bool) {
  return kerr(KError::Nxio);
}
KStatus cmd53_write(uint8_t, uint32_t, const void*, uint32_t, bool) {
  return kerr(KError::Nxio);
}
KStatus enable_function(uint8_t) { return kerr(KError::Nxio); }
KStatus set_block_size(uint8_t, uint16_t) { return kerr(KError::Nxio); }
}  // namespace SdioBus

#endif /* DAVEOS_BOARD_RPI4 */
