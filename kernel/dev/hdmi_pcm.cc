/*
 * Raspberry Pi 4 HDMI0 audio. The firmware owns the video pipeline; this
 * driver programs the MAI block and packet RAM, then feeds IEC958 subframes
 * to HD_MAI_DATA via BCM2711 DMA (DREQ 10) with automatic PIO fallback.
 */
#include "hdmi_pcm.h"

#include "board.h"
#include "cpu.h"
#include "dev_registry.h"
#include "irqsave.h"
#include "klock.h"
#include "loaded_device.h"
#include "pcm_abi.h"
#include "pmm.h"
#include "process.h"
#include "sched.h"
#include "thread.h"
#include "timer.h"
#include "uaccess.h"

#include <new>
#include <stdio.h>
#include <string.h>

#ifndef DAVEOS_BOARD_RPI4

bool hdmi_pcm_start(uint32_t) { return false; }
void hdmi_pcm_stop() {}

extern "C" int daveos_hdmi_pcm_start(uint32_t pixel_clock_hz) {
  return hdmi_pcm_start(pixel_clock_hz) ? 0 : -1;
}
extern "C" void daveos_hdmi_pcm_stop() { hdmi_pcm_stop(); }

#else

namespace {

constexpr uintptr_t kHdmi0 = 0xfef00700u;
constexpr uintptr_t kPhy = 0xfef00f00u;
constexpr uintptr_t kPacket = 0xfef01b00u;
constexpr uintptr_t kHd = 0xfef20000u;
constexpr uintptr_t kMbox = 0xfe00b880u;
constexpr uintptr_t kDmaBase = 0xfe007000u;
constexpr uintptr_t kDmaEnable = 0xfe007ff0u;
constexpr uint32_t kHdMaiDataBus = 0x7ef2001cu;
constexpr uint32_t kMaiDreq = 10u;

constexpr uint32_t kMaiChannelMap = 0x09c / 4;
constexpr uint32_t kMaiConfig = 0x0a0 / 4;
constexpr uint32_t kAudioPacketConfig = 0x0b8 / 4;
constexpr uint32_t kRamPacketConfig = 0x0bc / 4;
constexpr uint32_t kRamPacketStatus = 0x0c4 / 4;
constexpr uint32_t kCrpCfg = 0x0c8 / 4;
constexpr uint32_t kCts0 = 0x0cc / 4;
constexpr uint32_t kCts1 = 0x0d0 / 4;
constexpr uint32_t kScheduler = 0x0e0 / 4;
constexpr uint32_t kHorzA = 0x0e4 / 4;
constexpr uint32_t kHorzB = 0x0e8 / 4;
constexpr uint32_t kVertA0 = 0x0ec / 4;
constexpr uint32_t kVertB0 = 0x0f0 / 4;
constexpr uint32_t kGcpCfg = 0x178 / 4;
constexpr uint32_t kGcpWord1 = 0x17c / 4;
constexpr uint32_t kPhyCtl = 0x004 / 4;
constexpr uint32_t kPhyRngPwdn = 1u << 4;
constexpr uint32_t kCrpExternalCts = 1u << 24;
constexpr uint32_t kRamPacketEnable = 1u << 16;
constexpr uint32_t kRamPacketAudio = 1u << 4;
constexpr uint32_t kGcpEnable = 1u << 31;
constexpr uint32_t kGcpClearAvMute = 1u << 4;

constexpr uint32_t kMaiCtl = 0x010 / 4;
constexpr uint32_t kMaiThr = 0x014 / 4;
constexpr uint32_t kMaiFmt = 0x018 / 4;
constexpr uint32_t kMaiData = 0x01c / 4;
constexpr uint32_t kMaiSmp = 0x020 / 4;
constexpr uint32_t kFrameCount = 0x060 / 4;

constexpr uint32_t kMaiCtlFull = 1u << 11;
constexpr uint32_t kMaiCtlEnable = 1u << 3;

/* BCM2711 legacy DMA channel register offsets (in uint32_t words). */
constexpr uint32_t kDmaCs = 0x00 / 4;
constexpr uint32_t kDmaConblkAd = 0x04 / 4;
constexpr uint32_t kDmaTxfrLen = 0x14 / 4;
constexpr uint32_t kDmaNextConbk = 0x1c / 4;
constexpr uint32_t kDmaDebug = 0x20 / 4;

constexpr uint32_t kDmaCsActive = 1u << 0;
constexpr uint32_t kDmaCsEnd = 1u << 1;
constexpr uint32_t kDmaCsInt = 1u << 2;
constexpr uint32_t kDmaCsError = 1u << 8;
constexpr uint32_t kDmaCsWaitWrites = 1u << 28;
constexpr uint32_t kDmaCsDisdebug = 1u << 29;
constexpr uint32_t kDmaCsReset = 1u << 31;

constexpr uint32_t kDmaTiWaitResp = 1u << 3;
constexpr uint32_t kDmaTiDestDreq = 1u << 6;
constexpr uint32_t kDmaTiSrcInc = 1u << 8;
constexpr uint32_t kDmaTiNoWide = 1u << 26;

constexpr uint32_t kRate = 48000;
constexpr uint16_t kChannels = 2;
constexpr uint32_t kAudioClockHz = 108000000;
constexpr uint32_t kDefaultPixelHz = 148500000;

/* Each DMA chunk is one complete 192-frame IEC958 block (4.00 ms at 48 kHz).
 * 256 playback slots give 1024 ms of hardware ring capacity: interactive
 * streaming writes cap queued latency at 16 slots (64 ms), while larger
 * one-shot writes (such as the startup chime during boot) can queue up to
 * 200 slots (800 ms) straight into hardware DMA without stuttering under
 * kernel_lock contention. Slot 256 loops dithered silence whenever idle so
 * the HDMI sink stays locked and awake. */
constexpr uint32_t kDmaFramesPerChunk = 192u;
constexpr uint32_t kDmaWordsPerChunk = kDmaFramesPerChunk * 2u;
constexpr uint32_t kDmaChunkBytes = kDmaWordsPerChunk * sizeof(uint32_t);
constexpr uint32_t kDmaSlots = 256u;
constexpr uint32_t kDmaSilSlot = kDmaSlots;
constexpr uint32_t kDmaTotalSlots = kDmaSlots + 1u;
constexpr size_t kDmaCbPages = 3u;
constexpr size_t kDmaDataPages =
    (kDmaTotalSlots * kDmaChunkBytes + PAGE_SIZE - 1u) / PAGE_SIZE;
constexpr size_t kDmaPages = kDmaCbPages + kDmaDataPages;
constexpr uint32_t kDmaUserQueueLimit = 16u;
constexpr uint32_t kDmaBulkQueueLimit = 200u;
constexpr uintptr_t kDmaPaLimit = UINT64_C(0x40000000);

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

volatile uint32_t* g_hdmi = nullptr;
volatile uint32_t* g_phy = nullptr;
volatile uint32_t* g_packet = nullptr;
volatile uint32_t* g_hd = nullptr;
volatile uint32_t* g_dma = nullptr;
uint32_t g_dma_ch = 0;
uint8_t* g_dma_mem = nullptr;
DmaCb* g_cbs = nullptr;
uint32_t* g_dma_bufs = nullptr;
uint32_t g_cb_base_bus = 0;
uint32_t g_sil_cb_bus = 0;
bool g_dma_ok = false;
uint32_t g_dma_wr = 0;
int g_dma_tail = -1;
int16_t g_chunk_buf[kDmaWordsPerChunk];
uint32_t g_chunk_pos = 0;

bool g_ready = false;
bool g_registered = false;
bool g_open = false;
bool g_logged_write = false;
uint32_t g_frame = 0;

/* IEC958 even parity: set bit 31 when bits 0-30 already have an odd
 * number of ones. Circle's parity32 / __builtin_parity does the same. */
uint32_t odd_parity(uint32_t v) {
  v ^= v >> 16;
  v ^= v >> 8;
  v ^= v >> 4;
  v ^= v >> 2;
  v ^= v >> 1;
  return v & 1u;
}

uint8_t channel_status_bit(uint32_t frame, uint32_t channel) {
  /* Linux/ALSA HDMI PCM: consumer, 48 kHz, 16-bit. Channel 1 sets the
   * source/channel index bits in frames 16 and 20. */
  static const uint8_t kCs[5] = {
      0x04, 0x00, 0x00, 0x02, 0xd2,
  };
  if (channel != 0 && (frame == 16u || frame == 20u)) {
    return 1;
  }
  if (frame >= 40u) {
    return 0;
  }
  return static_cast<uint8_t>((kCs[frame >> 3] >> (frame & 7u)) & 1u);
}

uint32_t pack_subframe(int16_t sample, uint32_t subframe) {
  const uint32_t frame = (subframe / 2u) % 192u;
  const uint32_t channel = subframe & 1u;
  /* ALSA marks the B frame with preamble 0x8 on the first subframe of the
   * 192-frame block. The HDMI packetiser is programmed with the same
   * identifier. The 16-bit sample sits in bits 27:12. */
  const uint32_t preamble = (frame == 0 && channel == 0) ? 0x8u : 0u;
  uint32_t word = static_cast<uint32_t>(static_cast<uint16_t>(sample)) << 12;
  word |= static_cast<uint32_t>(channel_status_bit(frame, channel)) << 30;
  word |= odd_parity(word) << 31;
  word |= preamble;
  return word;
}

uint32_t dma_bus(const void* ptr) {
  return static_cast<uint32_t>(virt_to_phys(reinterpret_cast<uintptr_t>(ptr))) |
         0xc0000000u;
}

uint32_t cb_bus(uint32_t slot) { return g_cb_base_bus + slot * sizeof(DmaCb); }

int cb_index(uint32_t bus_addr) {
  if (bus_addr < g_cb_base_bus) {
    return -1;
  }
  const uint32_t off = bus_addr - g_cb_base_bus;
  if ((off % sizeof(DmaCb)) != 0) {
    return -1;
  }
  const uint32_t idx = off / sizeof(DmaCb);
  return idx < kDmaSlots ? static_cast<int>(idx) : -1;
}

bool mai_full() {
  return g_hd != nullptr && (g_hd[kMaiCtl] & kMaiCtlFull) != 0;
}

void wait_fifo_space() {
  if (!mai_full()) {
    return;
  }
  /* HDMI consumes samples on its own clock. Drop the kernel lock so other
   * CPUs run while this writer waits for FIFO space. */
  CpuLocal* cpu = this_cpu();
  uint32_t depth = cpu != nullptr ? cpu->bkl_depth : 0;
  for (uint32_t i = 0; i < depth; i++) {
    kernel_lock.release();
  }
  const uint64_t start = timer.count();
  const uint64_t limit = timer.freq() / 50; /* 20 ms */
  while (mai_full() && timer.count() - start < limit) {
    cpu_relax();
  }
  for (uint32_t i = 0; i < depth; i++) {
    kernel_lock.acquire();
  }
}

void write_sample_pio(int16_t sample) {
  wait_fifo_space();
  if (g_hd == nullptr) {
    return;
  }
  g_hd[kMaiData] = pack_subframe(sample, g_frame);
  g_frame++;
}

void clear_avmute();

void mai_stop() {
  if (g_hd == nullptr) {
    return;
  }
  /* Clear ENABLE, flush FIFO, and clear DLATE/ERRORE/ERRORF without RESET. */
  g_hd[kMaiCtl] = (1u << 15) | (1u << 9) | (1u << 2) | (1u << 1);
}

void mai_start() {
  if (g_hd == nullptr) {
    return;
  }
  mai_stop();
  clear_avmute();
  g_frame = 0;
  g_hd[kMaiCtl] = (2u << 4) | (1u << 13) | (1u << 12) | (1u << 8) | (1u << 3);
}

bool query_dma_channels(uint32_t* msg, uint32_t* mask_out) {
  memset(msg, 0, 64);
  msg[0] = 7u * 4u;
  msg[1] = 0u;
  msg[2] = 0x00060001u; /* GET_DMA_CHANNELS */
  msg[3] = 4u;
  msg[4] = 0u;
  msg[5] = 0u;
  msg[6] = 0u;
  const uintptr_t va = reinterpret_cast<uintptr_t>(msg);
  const uint32_t word = dma_bus(msg) | 8u;
  auto* regs = reinterpret_cast<volatile uint32_t*>(phys_to_virt(kMbox));
  const uint64_t end = timer.monotonic_ns() + 200000000ull;
  cpu_dcache_clean_range(va, 64);
  cpu_dma_barrier();
  while ((regs[0x38 / 4] & 0x80000000u) != 0) {
    if (timer.monotonic_ns() > end) {
      return false;
    }
  }
  regs[0x20 / 4] = word;
  cpu_dma_barrier();
  while (timer.monotonic_ns() < end) {
    if ((regs[0x18 / 4] & 0x40000000u) == 0 && regs[0] == word) {
      cpu_dma_barrier();
      cpu_dcache_invalidate_range(va, 64);
      cpu_dma_barrier();
      if (msg[1] == 0x80000000u) {
        *mask_out = msg[5];
        return true;
      }
      return false;
    }
  }
  return false;
}

void dma_stop() {
  if (g_dma != nullptr) {
    g_dma[kDmaCs] = kDmaCsReset;
    for (uint32_t i = 0; i < 100000u; i++) {
      if ((g_dma[kDmaCs] & kDmaCsReset) == 0) {
        break;
      }
      cpu_relax();
    }
  }
  g_dma_ok = false;
  g_dma_tail = -1;
  g_dma_wr = 0;
  g_chunk_pos = 0;
}

bool dma_init() {
  if (g_dma_ok) {
    return true;
  }
  if (g_dma_mem == nullptr) {
    auto pages =
        pmm.alloc_contiguous_below(kDmaPages, kDmaPaLimit, PageUse::Dma, true);
    if (!pages) {
      printf("hdmi-pcm: dma alloc failed, using PIO\n");
      return false;
    }
    g_dma_mem = static_cast<uint8_t*>(*pages);
    g_cbs = reinterpret_cast<DmaCb*>(g_dma_mem);
    g_dma_bufs =
        reinterpret_cast<uint32_t*>(g_dma_mem + kDmaCbPages * PAGE_SIZE);
    g_cb_base_bus = dma_bus(g_cbs);
    g_sil_cb_bus = cb_bus(kDmaSilSlot);
  }

  auto* mbox_buf = reinterpret_cast<uint32_t*>(g_dma_mem + 10240);
  uint32_t mask = 0;
  bool have_mask = query_dma_channels(mbox_buf, &mask);
  const uint32_t candidates[] = {5u, 4u, 2u, 0u};
  int chosen = -1;
  for (uint32_t ch : candidates) {
    if (have_mask && (mask & (1u << ch)) == 0) {
      continue;
    }
    auto* regs = reinterpret_cast<volatile uint32_t*>(
        phys_to_virt(kDmaBase + ch * 0x100u));
    if ((regs[kDmaCs] & kDmaCsActive) != 0) {
      continue;
    }
    chosen = static_cast<int>(ch);
    break;
  }
  if (chosen < 0) {
    printf("hdmi-pcm: no free DMA channel (mask=0x%x), using PIO\n", mask);
    return false;
  }

  g_dma_ch = static_cast<uint32_t>(chosen);
  g_dma = reinterpret_cast<volatile uint32_t*>(
      phys_to_virt(kDmaBase + g_dma_ch * 0x100u));
  auto* dma_en = reinterpret_cast<volatile uint32_t*>(phys_to_virt(kDmaEnable));
  *dma_en = *dma_en | (1u << g_dma_ch);

  g_dma[kDmaCs] = kDmaCsReset;
  for (uint32_t i = 0; i < 100000u; i++) {
    if ((g_dma[kDmaCs] & kDmaCsReset) == 0) {
      break;
    }
    cpu_relax();
  }
  g_dma[kDmaDebug] = 0x7u;
  g_dma[kDmaCs] = kDmaCsInt | kDmaCsEnd;

  const uint32_t ti = kDmaTiNoWide | (kMaiDreq << 16) | kDmaTiSrcInc |
                      kDmaTiDestDreq | kDmaTiWaitResp;
  uint32_t* sil_buf = g_dma_bufs + kDmaSilSlot * kDmaWordsPerChunk;
  for (uint32_t i = 0; i < kDmaWordsPerChunk; i++) {
    /* Inaudible +-1 LSB (-90 dBFS, 24 kHz Nyquist, zero DC) dither keeps HDMI
     * monitors with digital-zero auto-mute awake so short sounds aren't
     * clipped or faded in after idle periods. */
    const int16_t dither = ((i >> 1) & 1u) != 0 ? static_cast<int16_t>(1)
                                                : static_cast<int16_t>(-1);
    sil_buf[i] = pack_subframe(dither, i);
  }
  for (uint32_t s = 0; s < kDmaTotalSlots; s++) {
    g_cbs[s].ti = ti;
    g_cbs[s].src = dma_bus(g_dma_bufs + s * kDmaWordsPerChunk);
    g_cbs[s].dst = kHdMaiDataBus;
    g_cbs[s].len = kDmaChunkBytes;
    g_cbs[s].stride = 0;
    g_cbs[s].next = g_sil_cb_bus;
    g_cbs[s].pad[0] = 0;
    g_cbs[s].pad[1] = 0;
  }
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(g_dma_mem),
                         kDmaPages * PAGE_SIZE);
  cpu_dma_barrier();

  g_dma[kDmaConblkAd] = g_sil_cb_bus;
  cpu_dma_barrier();
  mai_start();
  g_dma[kDmaCs] = kDmaCsDisdebug | kDmaCsWaitWrites | (8u << 20) | (8u << 16) |
                  kDmaCsActive;

  /* Verify DREQ 10 is actually pacing DMA into HD_MAI_DATA. */
  const uint32_t rem0 = g_dma[kDmaTxfrLen];
  const uint64_t t0 = timer.count();
  const uint64_t wait = timer.freq() / 500u; /* 2 ms */
  while (timer.count() - t0 < wait) {
    cpu_relax();
  }
  const uint32_t cs = g_dma[kDmaCs];
  const uint32_t dbg = g_dma[kDmaDebug];
  const uint32_t con = g_dma[kDmaConblkAd];
  const uint32_t rem1 = g_dma[kDmaTxfrLen];

  if ((cs & kDmaCsError) != 0 || (cs & kDmaCsActive) == 0 ||
      con != g_sil_cb_bus || rem1 == rem0) {
    printf("hdmi-pcm: dma ch %u self-test failed mask=0x%x cs=0x%x dbg=0x%x "
           "con=0x%x rem=%u->%u, using PIO\n",
           g_dma_ch, mask, cs, dbg, con, rem0, rem1);
    dma_stop();
    return false;
  }

  g_dma_ok = true;
  g_dma_wr = 0;
  g_dma_tail = -1;
  g_chunk_pos = 0;
  printf("hdmi-pcm: dma ch %u active (mask=0x%x rem %u->%u mai=0x%x)\n",
         g_dma_ch, mask, rem0, rem1, g_hd[kMaiCtl]);
  return true;
}

void dma_kick_from_silence(uint32_t first_bus) {
  CpuLocal* cpu = this_cpu();
  uint32_t depth = cpu != nullptr ? cpu->bkl_depth : 0;
  for (uint32_t i = 0; i < depth; i++) {
    kernel_lock.release();
  }
  g_cbs[kDmaSilSlot].next = first_bus;
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(&g_cbs[kDmaSilSlot]),
                         sizeof(DmaCb));
  cpu_dma_barrier();
  const uint64_t start = timer.count();
  const uint64_t limit = timer.freq() / 50u; /* 20 ms */
  while (g_dma[kDmaConblkAd] == g_sil_cb_bus && timer.count() - start < limit) {
    cpu_relax();
  }
  /* Reset silence loop immediately before re-acquiring kernel_lock so lock
   * contention cannot let DMA loop back into first_bus and stutter. */
  g_cbs[kDmaSilSlot].next = g_sil_cb_bus;
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(&g_cbs[kDmaSilSlot]),
                         sizeof(DmaCb));
  cpu_dma_barrier();
  for (uint32_t i = 0; i < depth; i++) {
    kernel_lock.acquire();
  }
}

void dma_submit_batch(uint32_t first, uint32_t last) {
  const uint32_t first_bus = cb_bus(first);
  bool linked = false;

  if (g_dma_tail >= 0) {
    const uint32_t cur = g_dma[kDmaConblkAd];
    const int hw = cb_index(cur);
    const uint32_t dist =
        hw >= 0 ? (static_cast<uint32_t>(g_dma_tail - hw) & (kDmaSlots - 1u))
                : 0u;
    if (cur != g_sil_cb_bus && hw >= 0 && dist >= 1u) {
      g_cbs[g_dma_tail].next = first_bus;
      cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(&g_cbs[g_dma_tail]),
                             sizeof(DmaCb));
      cpu_dma_barrier();
      const uint32_t cur2 = g_dma[kDmaConblkAd];
      const int hw2 = cb_index(cur2);
      if (cur2 != g_sil_cb_bus && hw2 >= 0) {
        if (hw2 != g_dma_tail || g_dma[kDmaNextConbk] == first_bus) {
          linked = true;
        }
      }
    }
  }

  if (!linked) {
    const uint64_t t0 = timer.count();
    const uint64_t lim = timer.freq() / 50u; /* 20 ms */
    while (g_dma[kDmaConblkAd] != g_sil_cb_bus && timer.count() - t0 < lim) {
      scheduler.delay(1);
    }
    dma_kick_from_silence(first_bus);
  }

  g_dma_tail = static_cast<int>(last);
}

uint32_t dma_reserve_slot(int& batch_first, int& batch_last,
                          uint32_t& batch_count, uint32_t max_queued) {
  for (uint32_t spins = 0; spins < 50u; spins++) {
    const uint32_t cur = g_dma[kDmaConblkAd];
    if (cur == g_sil_cb_bus) {
      g_dma_tail = -1;
      break;
    }
    const int hw = cb_index(cur);
    if (hw < 0) {
      break;
    }
    const uint32_t in_flight =
        g_dma_tail >= 0
            ? ((static_cast<uint32_t>(g_dma_tail - hw) & (kDmaSlots - 1u)) + 1u)
            : 0u;
    if (g_dma_wr != static_cast<uint32_t>(hw) &&
        in_flight + batch_count < max_queued) {
      break;
    }
    if (batch_count > 0) {
      dma_submit_batch(static_cast<uint32_t>(batch_first),
                       static_cast<uint32_t>(batch_last));
      batch_first = -1;
      batch_last = -1;
      batch_count = 0;
    }
    scheduler.delay(1);
  }
  const uint32_t slot = g_dma_wr;
  g_dma_wr = (slot + 1u) & (kDmaSlots - 1u);
  return slot;
}

void dma_pack_and_queue(const int16_t* stereo_192, int& batch_first,
                        int& batch_last, uint32_t& batch_count,
                        uint32_t max_queued = kDmaUserQueueLimit,
                        uint32_t batch_limit = 4u) {
  const uint32_t slot =
      dma_reserve_slot(batch_first, batch_last, batch_count, max_queued);
  uint32_t* dst = g_dma_bufs + slot * kDmaWordsPerChunk;
  for (uint32_t i = 0; i < kDmaWordsPerChunk; i++) {
    dst[i] = pack_subframe(stereo_192[i], i);
  }
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(dst), kDmaChunkBytes);
  g_cbs[slot].next = g_sil_cb_bus;
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(&g_cbs[slot]),
                         sizeof(DmaCb));
  if (batch_count == 0) {
    batch_first = static_cast<int>(slot);
    batch_last = static_cast<int>(slot);
  } else {
    g_cbs[batch_last].next = cb_bus(slot);
    cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(&g_cbs[batch_last]),
                           sizeof(DmaCb));
    batch_last = static_cast<int>(slot);
  }
  cpu_dma_barrier();
  batch_count++;
  if (batch_count >= batch_limit) {
    dma_submit_batch(static_cast<uint32_t>(batch_first),
                     static_cast<uint32_t>(batch_last));
    batch_first = -1;
    batch_last = -1;
    batch_count = 0;
  }
}

bool map_regs() {
  g_hdmi = reinterpret_cast<volatile uint32_t*>(phys_to_virt(kHdmi0));
  g_phy = reinterpret_cast<volatile uint32_t*>(phys_to_virt(kPhy));
  g_packet = reinterpret_cast<volatile uint32_t*>(phys_to_virt(kPacket));
  g_hd = reinterpret_cast<volatile uint32_t*>(phys_to_virt(kHd));
  return g_hdmi != nullptr && g_phy != nullptr && g_packet != nullptr &&
         g_hd != nullptr;
}

struct HdmiTiming {
  uint32_t hap = 0;
  uint32_t vap = 0;
  uint32_t htotal = 0;
  uint32_t vtotal = 0;
};

bool read_timing(HdmiTiming* t) {
  if (t == nullptr || g_hdmi == nullptr) {
    return false;
  }
  const uint32_t horza = g_hdmi[kHorzA];
  const uint32_t horzb = g_hdmi[kHorzB];
  const uint32_t verta = g_hdmi[kVertA0];
  const uint32_t vertb = g_hdmi[kVertB0];
  t->hap = horza & 0x1fffu;
  t->vap = verta & 0x1fffu;
  t->htotal = t->hap + (horzb & 0x3ffu) + ((horzb >> 10) & 0x3ffu) +
              ((horzb >> 20) & 0x3ffu);
  t->vtotal = t->vap + ((verta >> 13) & 0x7fu) + ((verta >> 20) & 0x1fu) +
              (vertb & 0x1ffu);
  return t->htotal >= 640u && t->vtotal >= 480u;
}

/* CTS must match the TMDS pixel clock. Firmware clock 14 is PIXEL_BVB, a
 * 75/150/300 MHz floor, and clock 9 stays at 148.5 MHz on many 4K modes.
 * The HDMI totals times the measured refresh rate is the clock the sink
 * uses to recover audio. */
uint32_t pixel_clock_from_timings(const HdmiTiming& t, uint32_t* fps_out) {
  if (fps_out != nullptr) {
    *fps_out = 0;
  }
  if (g_hd == nullptr || t.htotal == 0 || t.vtotal == 0 || timer.freq() == 0) {
    return 0;
  }
  const uint32_t edge = g_hd[kFrameCount];
  const uint64_t sync_limit = timer.freq() / 10;
  const uint64_t sync_start = timer.count();
  while (g_hd[kFrameCount] == edge && timer.count() - sync_start < sync_limit) {
    cpu_relax();
  }
  const uint32_t f0 = g_hd[kFrameCount];
  const uint64_t t0 = timer.count();
  const uint64_t limit = timer.freq() / 2;
  while ((g_hd[kFrameCount] - f0) < 15u && timer.count() - t0 < limit) {
    cpu_relax();
  }
  const uint32_t frames = g_hd[kFrameCount] - f0;
  const uint64_t dt = timer.count() - t0;
  if (frames < 2u || dt == 0) {
    const uint64_t fallback = static_cast<uint64_t>(t.htotal) * t.vtotal * 60u;
    if (fps_out != nullptr) {
      *fps_out = 60;
    }
    return fallback <= 600000000u ? static_cast<uint32_t>(fallback) : 0;
  }
  const uint32_t fps = static_cast<uint32_t>(
      (static_cast<uint64_t>(frames) * timer.freq() + dt / 2) / dt);
  if (fps_out != nullptr) {
    *fps_out = fps;
  }
  if (fps < 23u || fps > 122u) {
    return 0;
  }
  const uint64_t hz = static_cast<uint64_t>(t.htotal) * t.vtotal * frames *
                      timer.freq() / dt;
  if (hz < 1000000u || hz > 600000000u) {
    return 0;
  }
  return static_cast<uint32_t>(hz);
}

bool wait_packet(uint32_t mask, bool set) {
  for (uint32_t spin = 0; spin < 1000000u; spin++) {
    const bool on = (g_hdmi[kRamPacketStatus] & mask) != 0;
    if (on == set) {
      return true;
    }
    cpu_relax();
  }
  return false;
}

void log_audio_regs(const char* when) {
  const uint32_t off = 4u * 9u;
  printf("hdmi-pcm: %s crp=0x%x cts0=%u cts1=%u pkt=0x%x/0x%x "
         "cfg=0x%x map=0x%x apkt=0x%x phy=0x%x info=%08x %08x "
         "mai=0x%x smp=0x%x fmt=0x%x gcp=0x%x/0x%x\n",
         when, g_hdmi[kCrpCfg], g_hdmi[kCts0], g_hdmi[kCts1],
         g_hdmi[kRamPacketConfig], g_hdmi[kRamPacketStatus],
         g_hdmi[kMaiConfig], g_hdmi[kMaiChannelMap],
         g_hdmi[kAudioPacketConfig], g_phy[kPhyCtl], g_packet[off + 0],
         g_packet[off + 1], g_hd[kMaiCtl], g_hd[kMaiSmp], g_hd[kMaiFmt],
         g_hdmi[kGcpCfg], g_hdmi[kGcpWord1]);
}

void clear_avmute() {
  uint32_t word = g_hdmi[kGcpWord1];
  word &= ~0xffu;
  word |= kGcpClearAvMute;
  g_hdmi[kGcpWord1] = word;
  g_hdmi[kGcpCfg] = g_hdmi[kGcpCfg] | kGcpEnable;
}

void program_audio(uint32_t pixel_hz) {
  HdmiTiming timing{};
  uint32_t fps = 0;
  const uint32_t measured =
      read_timing(&timing) ? pixel_clock_from_timings(timing, &fps) : 0;
  const uint32_t hinted = pixel_hz;
  if (hinted >= 25000000u) {
    pixel_hz = hinted;
  } else if (measured >= 1000000u) {
    pixel_hz = measured;
  } else {
    pixel_hz = kDefaultPixelHz;
  }

  const uint32_t avi = 2u * 9u;
  const uint32_t vic = g_packet[avi + 2] & 0x7fu;
  printf("hdmi-pcm: timing %ux%u total %ux%u fps %u measured %u Hz hint %u Hz "
         "raw %08x %08x %08x %08x fw crp=0x%x cts0=%u cts1=%u pkt=0x%x "
         "sched=0x%x hdmi=%u/%u avi=%08x %08x %08x vic %u\n",
         timing.hap, timing.vap, timing.htotal, timing.vtotal, fps, measured,
         hinted, g_hdmi[kHorzA], g_hdmi[kHorzB], g_hdmi[kVertA0],
         g_hdmi[kVertB0], g_hdmi[kCrpCfg], g_hdmi[kCts0], g_hdmi[kCts1],
         g_hdmi[kRamPacketConfig], g_hdmi[kScheduler],
         g_hdmi[kScheduler] & 1u, (g_hdmi[kScheduler] >> 1) & 1u,
         g_packet[avi], g_packet[avi + 1], g_packet[avi + 2], vic);

  /* Firmware owns HDMI video. Flush the MAI without RESET: pulsing RESET
   * while the firmware scanout is live has broken HDMI audio on Pi 4. */
  g_hd[kMaiCtl] = (1u << 15) | (1u << 2) | (1u << 1) | (1u << 9);
  g_hd[kMaiSmp] = (kAudioClockHz / kRate) << 8;
  g_hd[kMaiFmt] = (2u << 16) | (9u << 8);
  g_hd[kMaiThr] = (16u << 24) | (16u << 16) | (28u << 8) | 28u;
  g_hdmi[kMaiConfig] = (1u << 27) | (1u << 26) | (1u << 1) | 1u;
  g_hdmi[kMaiChannelMap] = 1u << 4;
  g_hdmi[kAudioPacketConfig] =
      (1u << 29) | (1u << 24) | (0x08u << 10) | (1u << 1) | 1u;

  const uint32_t n = 128u * kRate / 1000u;
  const uint32_t cts = static_cast<uint32_t>(
      (static_cast<uint64_t>(pixel_hz) * n) / (128u * kRate));
  g_hdmi[kCrpCfg] = kCrpExternalCts | n;
  g_hdmi[kCts0] = cts;
  g_hdmi[kCts1] = cts;

  /* Audio infoframe in packet RAM slot 4. Bytes are type, version, length,
   * checksum, then a stereo PCM header. */
  uint32_t pkt = g_hdmi[kRamPacketConfig] | kRamPacketEnable;
  g_hdmi[kRamPacketConfig] = pkt & ~kRamPacketAudio;
  if (!wait_packet(kRamPacketAudio, false)) {
    printf("hdmi-pcm: audio infoframe did not stop\n");
  }
  const uint32_t off = 4u * 9u;
  g_packet[off + 0] = 0x000a0184u;
  g_packet[off + 1] = 0x00000170u;
  for (uint32_t i = 2; i < 9; i++) {
    g_packet[off + i] = 0;
  }
  g_hdmi[kRamPacketConfig] = g_hdmi[kRamPacketConfig] | kRamPacketAudio;
  if (!wait_packet(kRamPacketAudio, true)) {
    printf("hdmi-pcm: audio infoframe did not start\n");
  }

  clear_avmute();
  g_phy[kPhyCtl] = g_phy[kPhyCtl] & ~kPhyRngPwdn;
  g_hd[kMaiCtl] = (2u << 4) | (1u << 13) | (1u << 12) | (1u << 8) | (1u << 3);
  g_frame = 0;
  g_logged_write = false;

  printf("hdmi-pcm: pixel %u Hz cts %u n %u sched=0x%x mai=0x%x\n", pixel_hz,
         cts, n, g_hdmi[kScheduler], g_hd[kMaiCtl]);
  log_audio_regs("programmed");
}

class HdmiPcmDevice final : public LoadedDevice {
 public:
  explicit HdmiPcmDevice(int flags = 0)
      : LoadedDevice(DAVEOS_PCM0_RDEV, "pcm0", flags) {}

  ~HdmiPcmDevice() override {
    if (opened_) {
      if (g_dma_ok && g_chunk_pos > 0) {
        for (uint32_t i = g_chunk_pos; i < kDmaWordsPerChunk; i++) {
          g_chunk_buf[i] = 0;
        }
        int bf = -1;
        int bl = -1;
        uint32_t bc = 0;
        dma_pack_and_queue(g_chunk_buf, bf, bl, bc);
        if (bc > 0) {
          dma_submit_batch(static_cast<uint32_t>(bf),
                           static_cast<uint32_t>(bl));
        }
        g_chunk_pos = 0;
      }
      IrqSave lock;
      if (!g_dma_ok) {
        mai_stop();
      }
      g_open = false;
    }
  }

  [[nodiscard]] KResult<std::unique_ptr<LoadedDevice>> open(
      int flags) const override {
    IrqSave lock;
    if (g_open) {
      return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Busy);
    }
    auto* inst = new (std::nothrow) HdmiPcmDevice(flags);
    if (inst == nullptr) {
      return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nomem);
    }
    inst->opened_ = true;
    g_open = true;
    g_logged_write = false;
    g_chunk_pos = 0;
    if (!g_dma_ok) {
      mai_start();
    }
    return std::unique_ptr<LoadedDevice>(inst);
  }

  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override {
    if (len == 0) {
      return int64_t{0};
    }
    if (!g_ready) {
      return kerr_t<int64_t>(KError::Nxio);
    }
    if (!g_logged_write) {
      g_logged_write = true;
      log_audio_regs(g_dma_ok ? "first-write-dma" : "first-write-pio");
    }
    uint8_t tmp[1024];
    size_t done = 0;
    int batch_first = -1;
    int batch_last = -1;
    uint32_t batch_count = 0;
    while (done < len) {
      size_t chunk = len - done;
      if (chunk > sizeof(tmp)) {
        chunk = sizeof(tmp);
      }
      chunk -= chunk % 4;
      if (chunk == 0) {
        break;
      }
      if (kfailed(UAccess::copyin(tmp, user_buf + done, chunk))) {
        if (g_dma_ok && batch_count > 0) {
          dma_submit_batch(static_cast<uint32_t>(batch_first),
                           static_cast<uint32_t>(batch_last));
        }
        return done > 0 ? static_cast<int64_t>(done)
                        : kerr_t<int64_t>(KError::Fault);
      }
      if (g_dma_ok) {
        const bool bulk = len > 16384u;
        const uint32_t queue_limit =
            bulk ? kDmaBulkQueueLimit : kDmaUserQueueLimit;
        const uint32_t batch_limit = bulk ? 192u : 4u;
        for (size_t i = 0; i < chunk; i += 2) {
          int16_t sample = static_cast<int16_t>(
              static_cast<uint16_t>(tmp[i]) |
              (static_cast<uint16_t>(tmp[i + 1]) << 8));
          g_chunk_buf[g_chunk_pos++] = sample;
          if (g_chunk_pos == kDmaWordsPerChunk) {
            dma_pack_and_queue(g_chunk_buf, batch_first, batch_last,
                               batch_count, queue_limit, batch_limit);
            g_chunk_pos = 0;
          }
        }
      } else {
        for (size_t i = 0; i < chunk; i += 2) {
          int16_t sample = static_cast<int16_t>(
              static_cast<uint16_t>(tmp[i]) |
              (static_cast<uint16_t>(tmp[i + 1]) << 8));
          write_sample_pio(sample);
        }
      }
      done += chunk;
    }
    if (g_dma_ok && batch_count > 0) {
      dma_submit_batch(static_cast<uint32_t>(batch_first),
                       static_cast<uint32_t>(batch_last));
    }
    return static_cast<int64_t>(done);
  }

  [[nodiscard]] KResult<int64_t> ioctl(unsigned long req,
                                      uintptr_t arg) override {
    DaveOsPcmParams p{};
    p.rate = kRate;
    p.channels = kChannels;
    p.format = DAVEOS_PCM_FORMAT_S16LE;
    if (req == DAVEOS_PCM_GET_PARAMS) {
      if (kfailed(UAccess::copyout(arg, &p, sizeof(p)))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{0};
    }
    if (req == DAVEOS_PCM_SET_PARAMS) {
      if (kfailed(UAccess::copyin(&p, arg, sizeof(p)))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      if (p.rate != kRate || p.channels != kChannels ||
          p.format != DAVEOS_PCM_FORMAT_S16LE) {
        return kerr_t<int64_t>(KError::Inval);
      }
      return int64_t{0};
    }
    return kerr_t<int64_t>(KError::Inval);
  }

 private:
  bool opened_ = false;
};

}  // namespace

bool hdmi_pcm_start(uint32_t pixel_clock_hz) {
  if (g_ready) {
    return true;
  }
  if (!map_regs()) {
    return false;
  }
  program_audio(pixel_clock_hz);
  if (!g_registered) {
    auto* proto = new (std::nothrow) HdmiPcmDevice();
    if (proto == nullptr) {
      return false;
    }
    if (!DevRegistry::add(std::unique_ptr<LoadedDevice>(proto))) {
      return false;
    }
    g_registered = true;
  }
  g_ready = true;
  const bool ok = (g_hd[kMaiCtl] & kMaiCtlEnable) != 0;
  (void)dma_init();
  if (!g_dma_ok) {
    mai_stop();
  }
  printf("hdmi-pcm: pcm0 48000 Hz stereo (%s)\n", g_dma_ok ? "dma" : "pio");
  return ok;
}

void hdmi_pcm_stop() {
  g_ready = false;
  dma_stop();
  mai_stop();
  if (g_registered) {
    DevRegistry::remove(DAVEOS_PCM0_RDEV);
    g_registered = false;
  }
}

namespace {

uint32_t g_async_hz = 0;
bool g_async_started = false;

void pcm_async_thread(void*) {
  const uint64_t t0 = timer.monotonic_ns();
  if (!hdmi_pcm_start(g_async_hz)) {
    printf("hdmi: HDMI audio did not start\n");
  }
  printf("hdmi: audio %llu ms\n",
         static_cast<unsigned long long>((timer.monotonic_ns() - t0) /
                                         1000000ull));
}

}  // namespace

extern "C" int daveos_hdmi_pcm_start(uint32_t pixel_clock_hz) {
  if (g_ready) {
    return 0;
  }
  g_async_hz = pixel_clock_hz;
  if (!g_async_started) {
    void* stack = thread_alloc_kstack();
    if (stack != nullptr &&
        scheduler.create("hdmi-pcm", pcm_async_thread, nullptr, 20, stack,
                         THREAD_KSTACK_SIZE)) {
      g_async_started = true;
      return 0;
    }
    thread_free_kstack(stack);
  }
  return hdmi_pcm_start(pixel_clock_hz) ? 0 : -1;
}

extern "C" void daveos_hdmi_pcm_stop() { hdmi_pcm_stop(); }

#endif
