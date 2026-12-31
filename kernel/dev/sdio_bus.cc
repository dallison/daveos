/* BCM2711 mmcnr SDIO host — CYW43455 WiFi on GPIO34-39 (ALT3). */
#include "sdio_bus.h"

#include "board.h"

#if defined(DAVEOS_BOARD_RPI4)

#include "cpu.h"
#include "irqsave.h"
#include "pmm.h"
#include "safety.h"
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
constexpr uint16_t kXferMulti = 1u << 5;

/* BCM2711 mmcnr base clock (firmware sets ~200 MHz). */
constexpr uint32_t kBaseClockHz = 200000000u;

/* CCCR addresses (SD spec). */
constexpr uint32_t kCccrIoEnable = 0x02;
constexpr uint32_t kCccrIoReady = 0x03;
constexpr uint32_t kCccrIoAbort = 0x06;
constexpr uint32_t kCccrBusIface = 0x07;

/* ---- BCM2711 legacy DMA engine ----
 * mmcnr has no bus master of its own (unlike EMMC2, which has ADMA2). The
 * system DMA engine moves words to and from its data port, paced by DREQ 11.
 * HDMI audio picks from channels 5, 4, 2 and 0, and an idle channel looks
 * free to it, so only channels outside that set are used here. All of these
 * are left to the ARM by the firmware. */
constexpr uintptr_t kDmaBasePhys = 0xfe007000u;
constexpr uint32_t kDmaEnableOff = 0xff0u;
constexpr uint32_t kDmaChannels[] = {6u, 8u, 9u, 10u};
constexpr uint32_t kSdioDreq = 11u;
constexpr uint32_t kSdioDataBus = 0x7e300000u + kBufData;

constexpr uint32_t kDmaCs = 0x00 / 4;
constexpr uint32_t kDmaConblkAd = 0x04 / 4;
constexpr uint32_t kDmaDebug = 0x20 / 4;

constexpr uint32_t kDmaCsActive = 1u << 0;
constexpr uint32_t kDmaCsEnd = 1u << 1;
constexpr uint32_t kDmaCsInt = 1u << 2;
constexpr uint32_t kDmaCsWaiting = 1u << 6; /* outstanding writes */
constexpr uint32_t kDmaCsError = 1u << 8;
constexpr uint32_t kDmaCsPriority = (8u << 20) | (8u << 16);
constexpr uint32_t kDmaCsWaitWrites = 1u << 28;
constexpr uint32_t kDmaCsReset = 1u << 31;
constexpr uint32_t kDmaDebugOutstanding = 0xfu << 4;

constexpr uint32_t kDmaTiWaitResp = 1u << 3;
constexpr uint32_t kDmaTiDestInc = 1u << 4;
constexpr uint32_t kDmaTiDestDreq = 1u << 6;
constexpr uint32_t kDmaTiSrcInc = 1u << 8;
constexpr uint32_t kDmaTiSrcDreq = 1u << 10;
constexpr uint32_t kDmaTiNoWide = 1u << 26;

/* Legacy channels address the low 1 GiB, through its uncached alias. */
constexpr uintptr_t kDmaPaLimit = UINT64_C(0x40000000);
constexpr uint32_t kDmaBusAlias = 0xc0000000u;
/* Below this the setup and cache maintenance cost more than PIO. */
constexpr uint32_t kDmaMinBytes = 256;
/* 511 blocks of 64 bytes, the largest CMD53 the driver issues, fit. */
constexpr size_t kDmaBufPages = 8;
constexpr size_t kDmaBufBytes = kDmaBufPages * PAGE_SIZE;
/* The largest transfer takes about 3 ms at 25 MHz x 4 bits. */
constexpr uint32_t kDmaTimeoutMs = 100;

struct alignas(32) DmaCb {
  uint32_t ti;
  uint32_t src;
  uint32_t dst;
  uint32_t len;
  uint32_t stride;
  uint32_t next;
  uint32_t pad[2];
};
static_assert(sizeof(DmaCb) == 32);

volatile uint32_t* dma_regs;
uint8_t* dma_buf; /* kDmaBufPages of data, then a page for the control block */
DmaCb* dma_cb;
bool dma_on;
bool dma_poisoned; /* Never reuse a possibly live CB, even on another channel. */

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

KStatus start_cmd53(uint32_t arg, uint16_t bs, uint32_t host_blocks,
                    bool write) {
  write32(kBlkSize, bs | (host_blocks << 16));

  uint16_t mode = write ? 0 : kXferRead;
  mode = static_cast<uint16_t>(mode | kXferBlkCountEn);
  if (host_blocks > 1) {
    mode = static_cast<uint16_t>(mode | kXferMulti);
  }

  uint32_t resp = 0;
  if (auto st = send_cmd(53, arg, &resp, mode, true); !st) {
    return st;
  }
  if ((resp & 0xcb00u) != 0) {
    return kerr(KError::Fault);
  }
  return kok();
}

/* PIO for CMD53: one host buffer (block) at a time, like sdhci.cc. */
KStatus transfer_pio(bool write, uint32_t block_bytes, uint32_t blocks,
                     uint8_t* buf) {
  if (block_bytes == 0 || (block_bytes & 3u) != 0 || blocks == 0) {
    return kerr(KError::Inval);
  }
  const uint32_t event = write ? kIntBufWrite : kIntBufRead;
  const uint32_t present_bit = write ? kPresentBufWrite : kPresentBufRead;
  const uint32_t words_per = block_bytes / 4u;
  for (uint32_t b = 0; b < blocks; b++) {
    for (int i = 0; i < 100000; i++) {
      uint32_t st = read32(kIntStat);
      if ((st & kIntError) != 0) {
        write32(kIntStat, st);
        return kerr(KError::Fault);
      }
      uint32_t present = read32(kPresent);
      if ((present & present_bit) != 0 && (st & event) != 0) {
        write32(kIntStat, event);
        break;
      }
      delay_us(2);
      if (i == 99999) {
        return kerr(KError::Fault);
      }
    }
    uint32_t* words =
        reinterpret_cast<uint32_t*>(buf + static_cast<size_t>(b) * block_bytes);
    for (uint32_t w = 0; w < words_per; w++) {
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
    delay_us(2);
  }
  return kerr(KError::Fault);
}

uint32_t dma_bus(const void* ptr) {
  return static_cast<uint32_t>(virt_to_phys(reinterpret_cast<uintptr_t>(ptr))) |
         kDmaBusAlias;
}

bool dma_idle() {
  constexpr uint32_t busy = kDmaCsActive | kDmaCsWaiting | kDmaCsReset;
  return (dma_regs[kDmaCs] & busy) == 0 &&
         (dma_regs[kDmaDebug] & kDmaDebugOutstanding) == 0;
}

/* A reset can clear the counters without proving that in-flight writes
 * reached memory. Require a confirmed drain before asserting reset. */
bool dma_reset() {
  dma_regs[kDmaCs] = 0; /* pause, so no new bus cycles start */
  for (int i = 0; i < 1000 && !dma_idle(); i++) {
    delay_us(1);
  }
  const bool drained = dma_idle();
  dma_regs[kDmaCs] = kDmaCsReset;
  for (int i = 0; i < 1000; i++) {
    if (dma_idle()) {
      dma_regs[kDmaDebug] = 0x7u; /* clear latched errors */
      dma_regs[kDmaCs] = kDmaCsInt | kDmaCsEnd;
      cpu_dma_barrier();
      return drained;
    }
    delay_us(1);
  }
  return false;
}

/* Claim a channel and a buffer. Failure leaves the bus on PIO. */
void dma_setup() {
  dma_on = false;
  if (dma_poisoned || !safety_dma_allowed()) {
    return;
  }
  if (dma_buf == nullptr) {
    auto pages = pmm.alloc_contiguous_below(kDmaBufPages + 1, kDmaPaLimit,
                                            PageUse::Dma, /*zero=*/true);
    if (!pages) {
      printf("sdio: no DMA buffer, using PIO\n");
      return;
    }
    dma_buf = static_cast<uint8_t*>(*pages);
    dma_cb = reinterpret_cast<DmaCb*>(dma_buf + kDmaBufBytes);
  }
  const uintptr_t engine = phys_to_virt(kDmaBasePhys);
  for (uint32_t ch : kDmaChannels) {
    auto* regs = reinterpret_cast<volatile uint32_t*>(engine + ch * 0x100u);
    if ((regs[kDmaCs] & kDmaCsActive) != 0) {
      continue;
    }
    auto* enable = reinterpret_cast<volatile uint32_t*>(engine + kDmaEnableOff);
    *enable = *enable | (1u << ch);
    dma_regs = regs;
    if (dma_reset()) {
      dma_on = true;
      printf("sdio: dma ch %u\n", ch);
      return;
    }
  }
  dma_regs = nullptr;
  printf("sdio: no free DMA channel, using PIO\n");
}

/* Move the data phase of a CMD53 whose response has already arrived. The
 * controller stops the SD clock while its FIFO is full or empty, so starting
 * the channel late loses nothing. The command and polled data phase are
 * synchronous, with IRQs off. */
KStatus transfer_dma(uint8_t func, bool write, void* data, uint32_t len) {
  const uintptr_t data_va = reinterpret_cast<uintptr_t>(data);
  if (write) {
    cpu_dcache_clean_range(data_va, len);
  } else {
    /* No dirty line may be evicted over what the engine writes. */
    cpu_dcache_invalidate_range(data_va, len);
  }
  dma_cb->ti = kDmaTiNoWide | kDmaTiWaitResp | (kSdioDreq << 16) |
               (write ? (kDmaTiSrcInc | kDmaTiDestDreq)
                      : (kDmaTiDestInc | kDmaTiSrcDreq));
  dma_cb->src = write ? dma_bus(data) : kSdioDataBus;
  dma_cb->dst = write ? kSdioDataBus : dma_bus(data);
  dma_cb->len = len;
  dma_cb->stride = 0;
  dma_cb->next = 0;
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(dma_cb), sizeof(DmaCb));
  cpu_dma_barrier();

  dma_regs[kDmaCs] = kDmaCsInt | kDmaCsEnd;
  dma_regs[kDmaConblkAd] = dma_bus(dma_cb);
  cpu_dma_barrier();
  dma_regs[kDmaCs] = kDmaCsWaitWrites | kDmaCsPriority | kDmaCsActive;

  const uint64_t start = timer.count();
  const uint64_t limit = timer.freq() / 1000u * kDmaTimeoutMs;
  uint32_t cs = 0;
  uint32_t st = 0;
  bool done = false;
  bool expired = false;
  while (!done && !expired) {
    expired = timer.count() - start >= limit; /* always sample once after */
    cs = dma_regs[kDmaCs];
    st = read32(kIntStat);
    if ((st & kIntError) != 0 || (cs & kDmaCsError) != 0) {
      break;
    }
    done = (cs & kDmaCsEnd) != 0 && (st & kIntXfer) != 0 && dma_idle();
  }
  if (!done) {
    const uint32_t debug = dma_regs[kDmaDebug];
    const bool stopped = dma_reset();
    if (!stopped) {
      dma_poisoned = true;
    }
    write32(kIntStat, 0xffffffffu);
    (void)soft_reset(kResetCmd);
    (void)soft_reset(kResetDat);
    /* A bus error (CRC, card timeout) says nothing about the engine. */
    if (!stopped || (st & kIntError) == 0) {
      dma_on = false;
      printf("sdio: dma failed cs=%x debug=%x int=%x, using PIO\n", cs, debug,
             st);
    }
    /* The card may still be in its data phase. */
    (void)SdioBus::cmd52_write(0, kCccrIoAbort, func & 7);
    return kerr(KError::Fault);
  }
  write32(kIntStat, kIntXfer | kIntBufRead | kIntBufWrite);
  if (!write) {
    cpu_dma_barrier();
    /* Drop lines the CPU fetched speculatively during the transfer. */
    cpu_dcache_invalidate_range(data_va, len);
  }
  return kok();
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
  /* Retire the old channel before touching its FIFO or choosing a new
   * channel. A later successful reset cannot revoke a past quarantine. */
  {
    IrqSave lock;
    dma_on = false;
    if (dma_regs != nullptr && !dma_reset()) {
      dma_poisoned = true;
      printf("sdio: DMA channel still busy, refusing reprobe\n");
      return -1;
    }
    dma_regs = nullptr;
  }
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

  dma_setup();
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

KStatus cmd53_xfer(uint8_t func, uint32_t addr, void* buf, uint32_t len,
                   bool block, bool write) {
  if (len == 0 || buf == nullptr) {
    return kerr(KError::Inval);
  }
  IrqSave lock;
  uint16_t bs = block_sizes[func & 7];
  uint32_t host_blocks = 1;
  uint32_t block_bytes = len;
  uint32_t count = len;
  if (block) {
    if (bs == 0 || (len % bs) != 0) {
      return kerr(KError::Inval);
    }
    host_blocks = len / bs;
    block_bytes = bs;
    count = host_blocks;
    /* CMD53 count is 9 bits; 0 means infinite in block mode — never send 512. */
    if (count == 0 || count > 511u) {
      return kerr(KError::Inval);
    }
  } else {
    if (len > 512u) {
      return kerr(KError::Inval);
    }
    /* Byte mode: count 0 means 512 bytes. */
    count = (len == 512u) ? 0u : len;
    /* Pad host block size to a multiple of 4 for word PIO. */
    block_bytes = (len + 3u) & ~3u;
    if (block_bytes == 0) {
      block_bytes = 4;
    }
    bs = static_cast<uint16_t>(block_bytes);
  }

  uint32_t arg = (write ? (1u << 31) : 0u) |
                 (static_cast<uint32_t>(func & 7) << 28) |
                 (block ? (1u << 27) : 0u) | (1u << 26) |
                 ((addr & 0x1ffffu) << 9) | (count & 0x1ffu);

  if (auto st = start_cmd53(arg, bs, host_blocks, write); !st) {
    return st;
  }

  if (dma_on && block && len >= kDmaMinBytes && len <= kDmaBufBytes &&
      (len & 3u) == 0) {
    if (write) {
      memcpy(dma_buf, buf, len);
    }
    auto st = transfer_dma(func, write, dma_buf, len);
    if (st && !write) {
      memcpy(buf, dma_buf, len);
    }
    return st;
  }

  uint32_t transfer_bytes = host_blocks * block_bytes;
  uint8_t scratch[512];
  uint8_t* pio_buf = reinterpret_cast<uint8_t*>(buf);
  bool aligned = ((reinterpret_cast<uintptr_t>(buf) & 3u) == 0) &&
                 (len % 4u == 0) && (block_bytes == len || block);
  if (!aligned) {
    if (transfer_bytes > sizeof(scratch)) {
      return kerr(KError::Inval);
    }
    memset(scratch, 0, sizeof(scratch));
    if (write) {
      memcpy(scratch, buf, len);
    }
    pio_buf = scratch;
  }
  if (auto st = transfer_pio(write, block_bytes, host_blocks, pio_buf); !st) {
    return st;
  }
  if (!aligned && !write) {
    memcpy(buf, scratch, len);
  }
  return kok();
}

KStatus cmd53_read(uint8_t func, uint32_t addr, void* buf, uint32_t len,
                   bool block) {
  return cmd53_xfer(func, addr, buf, len, block, /*write=*/false);
}

KStatus cmd53_write(uint8_t func, uint32_t addr, const void* buf,
                    uint32_t len, bool block) {
  return cmd53_xfer(func, addr, const_cast<void*>(buf), len, block,
                    /*write=*/true);
}

KStatus read_lease(void* slot_base, uint32_t offset, uint32_t len,
                   bool& quarantine) {
  constexpr uint32_t kSlotBytes = 2048;
  constexpr uint16_t kF2Block = 64;
  quarantine = false;
  IrqSave lock;
  const uintptr_t va = reinterpret_cast<uintptr_t>(slot_base);
  /* The range invalidations round out to 64-byte lines. Both ends stay
   * inside the slot, including when the prefix shares the first line. */
  if (!ready || !dma_on || block_sizes[2] != kF2Block ||
      slot_base == nullptr || (va & 63u) != 0 || (offset & 3u) != 0 ||
      len < kDmaMinBytes || len % kF2Block != 0 || len > kSlotBytes ||
      offset > kSlotBytes - len || virt_to_phys(va) > kDmaPaLimit - kSlotBytes) {
    return kerr(KError::Again);
  }

  auto* dst = static_cast<uint8_t*>(slot_base) + offset;
  // Preserve both partial lines and the initial zero fill of a newly
  // shared page, even if DMA aborts before overwriting the whole range.
  cpu_dcache_clean_range(va + offset, len);
  /* CMD53 read, F2, block mode, fixed FIFO address zero (OP_CODE clear).
   * From here on even a failed command may have consumed FIFO data. */
  const uint32_t blocks = len / kF2Block;
  const uint32_t arg = (2u << 28) | (1u << 27) | blocks;
  if (auto st = start_cmd53(arg, kF2Block, blocks, /*write=*/false); !st) {
    return st;
  }
  auto st = transfer_dma(2, /*write=*/false, dst, len);
  quarantine = dma_poisoned;
  return st;
}

bool dma_enabled() { return dma_on; }

void set_dma_enabled(bool on) {
  dma_on = on && !dma_poisoned && dma_regs != nullptr;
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
KStatus read_lease(void*, uint32_t, uint32_t, bool& quarantine) {
  quarantine = false;
  return kerr(KError::Again);
}
bool dma_enabled() { return false; }
void set_dma_enabled(bool) {}
KStatus enable_function(uint8_t) { return kerr(KError::Nxio); }
KStatus set_block_size(uint8_t, uint16_t) { return kerr(KError::Nxio); }
}  // namespace SdioBus

#endif /* DAVEOS_BOARD_RPI4 */
