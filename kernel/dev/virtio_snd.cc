/*
 * virtio-sound playback for QEMU virt. Userspace writes S16LE frames to
 * /dev/pcm0; this driver feeds the output stream through the tx queue.
 */
#include "virtio_snd.h"

#include "board.h"
#include "cpu.h"
#include "dev_registry.h"
#include "intc.h"
#include "irq_registry.h"
#include "irqsave.h"
#include "loaded_device.h"
#include "pcm_abi.h"
#include "pmm.h"
#include "poll.h"
#include "poll_wait.h"
#include "process.h"
#include "sched.h"
#include "thread.h"
#include "uaccess.h"
#include "vfs.h"

#include <new>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

namespace {

constexpr uint32_t VIRTIO_MAGIC = 0x74726976u;
constexpr uint32_t VIRTIO_VERSION_MODERN = 2;
constexpr uint32_t VIRTIO_DEV_SOUND = 25;

constexpr uint32_t VIRTIO_STATUS_ACK = 1;
constexpr uint32_t VIRTIO_STATUS_DRIVER = 2;
constexpr uint32_t VIRTIO_STATUS_FEATURES_OK = 8;
constexpr uint32_t VIRTIO_STATUS_DRIVER_OK = 4;
constexpr uint32_t VIRTIO_STATUS_FAILED = 128;

constexpr uint32_t REG_MAGIC = 0x000 / 4;
constexpr uint32_t REG_VERSION = 0x004 / 4;
constexpr uint32_t REG_DEVICE_ID = 0x008 / 4;
constexpr uint32_t REG_DEVICE_FEATURES = 0x010 / 4;
constexpr uint32_t REG_DEVICE_FEATURES_SEL = 0x014 / 4;
constexpr uint32_t REG_DRIVER_FEATURES = 0x020 / 4;
constexpr uint32_t REG_DRIVER_FEATURES_SEL = 0x024 / 4;
constexpr uint32_t REG_QUEUE_SEL = 0x030 / 4;
constexpr uint32_t REG_QUEUE_NUM_MAX = 0x034 / 4;
constexpr uint32_t REG_QUEUE_NUM = 0x038 / 4;
constexpr uint32_t REG_QUEUE_READY = 0x044 / 4;
constexpr uint32_t REG_QUEUE_NOTIFY = 0x050 / 4;
constexpr uint32_t REG_INTERRUPT_STATUS = 0x060 / 4;
constexpr uint32_t REG_INTERRUPT_ACK = 0x064 / 4;
constexpr uint32_t REG_STATUS = 0x070 / 4;
constexpr uint32_t REG_QUEUE_DESC_LOW = 0x080 / 4;
constexpr uint32_t REG_QUEUE_DRIVER_LOW = 0x090 / 4;
constexpr uint32_t REG_QUEUE_DEVICE_LOW = 0x0a0 / 4;
constexpr uint32_t REG_CONFIG = 0x100 / 4;

constexpr uint16_t VIRTQ_DESC_F_NEXT = 1;
constexpr uint16_t VIRTQ_DESC_F_WRITE = 2;

constexpr uint32_t Q_CONTROL = 0;
constexpr uint32_t Q_EVENT = 1;
constexpr uint32_t Q_TX = 2;
constexpr uint32_t Q_RX = 3;

constexpr uint16_t kCtrlQueue = 8;
constexpr uint16_t kEventQueue = 8;
constexpr uint16_t kTxQueue = 16;
constexpr uint16_t kRxQueue = 4;

constexpr uint32_t VIRTIO_SND_R_PCM_INFO = 0x0100;
constexpr uint32_t VIRTIO_SND_R_PCM_SET_PARAMS = 0x0101;
constexpr uint32_t VIRTIO_SND_R_PCM_PREPARE = 0x0102;
constexpr uint32_t VIRTIO_SND_R_PCM_START = 0x0104;
constexpr uint32_t VIRTIO_SND_S_OK = 0x8000;
constexpr uint8_t VIRTIO_SND_PCM_FMT_S16 = 5;
constexpr uint8_t VIRTIO_SND_PCM_RATE_48000 = 7;
constexpr uint8_t VIRTIO_SND_D_OUTPUT = 0;

constexpr uint32_t kRate = 48000;
constexpr uint16_t kChannels = 2;
constexpr uint32_t kFrameBytes = kChannels * 2u;
constexpr uint32_t kPeriodFrames = 480;
constexpr uint32_t kPeriodBytes = kPeriodFrames * kFrameBytes;
constexpr uint32_t kBufferBytes = kPeriodBytes * 4u;
constexpr uint16_t kTxSlots = 4;
constexpr size_t kRingBytes = 32 * 1024;
constexpr size_t kTxSlotBytes = 16 + kPeriodBytes + 16;

struct VirtqDesc {
  uint64_t addr;
  uint32_t len;
  uint16_t flags;
  uint16_t next;
};

struct VirtqUsedElem {
  uint32_t id;
  uint32_t len;
};

struct Queue {
  void* page = nullptr;
  uint16_t size = 0;
  uint16_t avail = 0;
  uint16_t last_used = 0;
};

struct SndPcmInfo {
  uint32_t hda_fn_nid;
  uint32_t features;
  uint64_t formats;
  uint64_t rates;
  uint8_t direction;
  uint8_t channels_min;
  uint8_t channels_max;
  uint8_t padding[5];
};

uint32_t mmio_read(volatile uint32_t* mmio, uint32_t reg) { return mmio[reg]; }

void mmio_write(volatile uint32_t* mmio, uint32_t reg, uint32_t val) {
  mmio[reg] = val;
}

void write_pa64(volatile uint32_t* mmio, uint32_t low_reg, uint64_t pa) {
  mmio_write(mmio, low_reg, static_cast<uint32_t>(pa));
  mmio_write(mmio, low_reg + 1, static_cast<uint32_t>(pa >> 32));
}

VirtqDesc* desc_of(Queue& q) { return static_cast<VirtqDesc*>(q.page); }

uint16_t* avail_idx(Queue& q) {
  return reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(q.page) +
                                    sizeof(VirtqDesc) * q.size + 2);
}

uint16_t* avail_ring(Queue& q) {
  return reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(q.page) +
                                    sizeof(VirtqDesc) * q.size + 4);
}

uint16_t* used_idx(Queue& q) {
  uintptr_t off = sizeof(VirtqDesc) * q.size + 4 + 2 * q.size;
  off = (off + 3u) & ~uintptr_t{3};
  return reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(q.page) + off + 2);
}

VirtqUsedElem* used_ring(Queue& q) {
  uintptr_t off = sizeof(VirtqDesc) * q.size + 4 + 2 * q.size;
  off = (off + 3u) & ~uintptr_t{3};
  return reinterpret_cast<VirtqUsedElem*>(static_cast<uint8_t*>(q.page) + off +
                                         4);
}

class SndHw {
 public:
  [[nodiscard]] bool init(uintptr_t va, uint32_t slot);
  void handle_irq();
  [[nodiscard]] bool ready() const { return ready_; }
  [[nodiscard]] size_t write_frames(const uint8_t* src, size_t bytes);
  [[nodiscard]] size_t space() const;
  void wake_writer();

  Thread* waiter = nullptr;
  Process* waiter_proc = nullptr;
  PollWaitQueue pollers;

 private:
  [[nodiscard]] bool setup_queue(uint32_t qidx, Queue& q, uint16_t want);
  [[nodiscard]] bool ctrl(const void* req, size_t req_len, void* resp,
                          size_t resp_len);
  [[nodiscard]] bool setup_stream();
  void post_event(uint16_t slot);
  void reclaim_tx();
  void pump_tx();
  void fill_period(uint8_t* dst);
  void notify(uint32_t qidx);

  volatile uint32_t* mmio_ = nullptr;
  uint32_t irq_ = 0;
  bool irq_registered_ = false;
  bool ready_ = false;
  uint32_t stream_id_ = 0;

  Queue ctrl_{};
  Queue event_{};
  Queue tx_{};
  Queue rx_{};
  void* event_bufs_ = nullptr;
  void* tx_bufs_ = nullptr;
  void* ctrl_req_ = nullptr;
  void* ctrl_resp_ = nullptr;
  uint8_t tx_busy_[kTxSlots]{};

  uint8_t ring_[kRingBytes]{};
  size_t ring_head_ = 0;
  size_t ring_used_ = 0;
};

SndHw g_hw;
bool g_registered = false;
bool g_open = false;

bool SndHw::setup_queue(uint32_t qidx, Queue& q, uint16_t want) {
  mmio_write(mmio_, REG_QUEUE_SEL, qidx);
  uint32_t qmax = mmio_read(mmio_, REG_QUEUE_NUM_MAX);
  if (qmax < want) {
    return false;
  }
  auto page = pmm.alloc();
  if (!page) {
    return false;
  }
  q.page = *page;
  q.size = want;
  q.avail = 0;
  q.last_used = 0;
  mmio_write(mmio_, REG_QUEUE_NUM, want);
  memset(q.page, 0, PAGE_SIZE);
  uintptr_t qpa = virt_to_phys(reinterpret_cast<uintptr_t>(q.page));
  uintptr_t desc_pa = qpa;
  uintptr_t avail_pa =
      qpa + sizeof(VirtqDesc) * want;
  uintptr_t used_off = sizeof(VirtqDesc) * want + 4 + 2 * want;
  used_off = (used_off + 3u) & ~uintptr_t{3};
  write_pa64(mmio_, REG_QUEUE_DESC_LOW, desc_pa);
  write_pa64(mmio_, REG_QUEUE_DRIVER_LOW, avail_pa);
  write_pa64(mmio_, REG_QUEUE_DEVICE_LOW, qpa + used_off);
  mmio_write(mmio_, REG_QUEUE_READY, 1);
  return true;
}

void SndHw::notify(uint32_t qidx) {
  mmio_write(mmio_, REG_QUEUE_SEL, qidx);
  mmio_write(mmio_, REG_QUEUE_NOTIFY, qidx);
}

bool SndHw::ctrl(const void* req, size_t req_len, void* resp, size_t resp_len) {
  memcpy(ctrl_req_, req, req_len);
  memset(ctrl_resp_, 0, resp_len);
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(ctrl_req_), req_len);
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(ctrl_resp_), resp_len);

  auto* d = desc_of(ctrl_);
  d[0].addr = virt_to_phys(reinterpret_cast<uintptr_t>(ctrl_req_));
  d[0].len = static_cast<uint32_t>(req_len);
  d[0].flags = VIRTQ_DESC_F_NEXT;
  d[0].next = 1;
  d[1].addr = virt_to_phys(reinterpret_cast<uintptr_t>(ctrl_resp_));
  d[1].len = static_cast<uint32_t>(resp_len);
  d[1].flags = VIRTQ_DESC_F_WRITE;
  d[1].next = 0;
  uint16_t slot = static_cast<uint16_t>(ctrl_.avail % ctrl_.size);
  avail_ring(ctrl_)[slot] = 0;
  cpu_memory_barrier();
  ctrl_.avail = static_cast<uint16_t>(ctrl_.avail + 1);
  *avail_idx(ctrl_) = ctrl_.avail;
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(ctrl_.page), PAGE_SIZE);
  cpu_memory_barrier();
  notify(Q_CONTROL);

  for (unsigned spin = 0; spin < 4000000u; spin++) {
    cpu_dcache_invalidate_range(reinterpret_cast<uintptr_t>(ctrl_.page),
                                PAGE_SIZE);
    if (ctrl_.last_used != *used_idx(ctrl_)) {
      ctrl_.last_used = *used_idx(ctrl_);
      cpu_dcache_invalidate_range(reinterpret_cast<uintptr_t>(ctrl_resp_),
                                  resp_len);
      uint32_t status = 0;
      memcpy(&status, ctrl_resp_, sizeof(status));
      if (resp != nullptr && resp_len > 0) {
        memcpy(resp, ctrl_resp_, resp_len);
      }
      return status == VIRTIO_SND_S_OK;
    }
    if ((spin & 63u) == 0u) {
      cpu_wait_for_interrupt();
    }
  }
  return false;
}

void SndHw::post_event(uint16_t slot) {
  auto* buf = static_cast<uint8_t*>(event_bufs_) + static_cast<size_t>(slot) * 16;
  auto* d = desc_of(event_);
  d[slot].addr = virt_to_phys(reinterpret_cast<uintptr_t>(buf));
  d[slot].len = 16;
  d[slot].flags = VIRTQ_DESC_F_WRITE;
  d[slot].next = 0;
  uint16_t idx = static_cast<uint16_t>(event_.avail % event_.size);
  avail_ring(event_)[idx] = slot;
  cpu_memory_barrier();
  event_.avail = static_cast<uint16_t>(event_.avail + 1);
  *avail_idx(event_) = event_.avail;
  cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(event_.page), PAGE_SIZE);
  cpu_memory_barrier();
  notify(Q_EVENT);
}

bool SndHw::setup_stream() {
  uint32_t streams = mmio_read(mmio_, REG_CONFIG + 1);
  if (streams == 0) {
    return false;
  }
  uint8_t req[16]{};
  uint32_t code = VIRTIO_SND_R_PCM_INFO;
  uint32_t start = 0;
  uint32_t count = streams;
  uint32_t size = sizeof(SndPcmInfo);
  memcpy(req + 0, &code, 4);
  memcpy(req + 4, &start, 4);
  memcpy(req + 8, &count, 4);
  memcpy(req + 12, &size, 4);

  uint8_t resp[4 + sizeof(SndPcmInfo) * 8]{};
  size_t resp_len = 4 + sizeof(SndPcmInfo) * streams;
  if (resp_len > sizeof(resp)) {
    resp_len = sizeof(resp);
    count = 8;
    memcpy(req + 8, &count, 4);
  }
  if (!ctrl(req, sizeof(req), resp, resp_len)) {
    printf("virtio-snd: PCM_INFO failed\n");
    return false;
  }
  bool found = false;
  uint32_t n = count;
  for (uint32_t i = 0; i < n; i++) {
    SndPcmInfo info{};
    memcpy(&info, resp + 4 + i * sizeof(SndPcmInfo), sizeof(info));
    if (info.direction != VIRTIO_SND_D_OUTPUT) {
      continue;
    }
    if ((info.formats & (1ull << VIRTIO_SND_PCM_FMT_S16)) == 0) {
      continue;
    }
    if ((info.rates & (1ull << VIRTIO_SND_PCM_RATE_48000)) == 0) {
      continue;
    }
    if (info.channels_min > kChannels || info.channels_max < kChannels) {
      continue;
    }
    stream_id_ = i;
    found = true;
    break;
  }
  if (!found) {
    printf("virtio-snd: no 48000 Hz S16 stereo output stream\n");
    return false;
  }

  uint32_t sid = stream_id_;
  uint8_t set[24]{};
  code = VIRTIO_SND_R_PCM_SET_PARAMS;
  uint32_t buffer_bytes = kBufferBytes;
  uint32_t period_bytes = kPeriodBytes;
  uint32_t features = 0;
  memcpy(set + 0, &code, 4);
  memcpy(set + 4, &sid, 4);
  memcpy(set + 8, &buffer_bytes, 4);
  memcpy(set + 12, &period_bytes, 4);
  memcpy(set + 16, &features, 4);
  set[20] = static_cast<uint8_t>(kChannels);
  set[21] = VIRTIO_SND_PCM_FMT_S16;
  set[22] = VIRTIO_SND_PCM_RATE_48000;
  set[23] = 0;
  uint32_t status_buf[2]{};
  if (!ctrl(set, sizeof(set), status_buf, sizeof(status_buf))) {
    printf("virtio-snd: SET_PARAMS failed\n");
    return false;
  }

  uint8_t pcm_hdr[8]{};
  code = VIRTIO_SND_R_PCM_PREPARE;
  memcpy(pcm_hdr + 0, &code, 4);
  memcpy(pcm_hdr + 4, &sid, 4);
  if (!ctrl(pcm_hdr, sizeof(pcm_hdr), status_buf, sizeof(status_buf))) {
    printf("virtio-snd: PREPARE failed\n");
    return false;
  }

  pump_tx();

  code = VIRTIO_SND_R_PCM_START;
  memcpy(pcm_hdr + 0, &code, 4);
  if (!ctrl(pcm_hdr, sizeof(pcm_hdr), status_buf, sizeof(status_buf))) {
    printf("virtio-snd: START failed\n");
    return false;
  }
  return true;
}

void SndHw::fill_period(uint8_t* dst) {
  size_t n = kPeriodBytes;
  size_t got = 0;
  while (got < n && ring_used_ > 0) {
    dst[got++] = ring_[ring_head_];
    ring_head_ = (ring_head_ + 1) % kRingBytes;
    ring_used_--;
  }
  if (got < n) {
    memset(dst + got, 0, n - got);
  }
}

void SndHw::reclaim_tx() {
  cpu_dcache_invalidate_range(reinterpret_cast<uintptr_t>(tx_.page), PAGE_SIZE);
  uint16_t used = *used_idx(tx_);
  while (tx_.last_used != used) {
    uint16_t slot = static_cast<uint16_t>(tx_.last_used % tx_.size);
    VirtqUsedElem el = used_ring(tx_)[slot];
    uint16_t head = static_cast<uint16_t>(el.id);
    if (head < kTxSlots * 3 && (head % 3) == 0) {
      tx_busy_[head / 3] = 0;
    }
    tx_.last_used = static_cast<uint16_t>(tx_.last_used + 1);
  }
}

void SndHw::pump_tx() {
  if (!ready_ && mmio_ == nullptr) {
    return;
  }
  reclaim_tx();
  bool posted = false;
  for (uint16_t i = 0; i < kTxSlots; i++) {
    if (tx_busy_[i] != 0) {
      continue;
    }
    auto* base = static_cast<uint8_t*>(tx_bufs_) + i * kTxSlotBytes;
    uint8_t* hdr = base;
    uint8_t* pcm = base + 16;
    uint8_t* st = base + 16 + kPeriodBytes;
    uint32_t sid = stream_id_;
    memcpy(hdr, &sid, 4);
    fill_period(pcm);
    memset(st, 0, 8);
    cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(base), kTxSlotBytes);

    uint16_t d0 = static_cast<uint16_t>(i * 3);
    auto* d = desc_of(tx_);
    d[d0].addr = virt_to_phys(reinterpret_cast<uintptr_t>(hdr));
    d[d0].len = 4;
    d[d0].flags = VIRTQ_DESC_F_NEXT;
    d[d0].next = static_cast<uint16_t>(d0 + 1);
    d[d0 + 1].addr = virt_to_phys(reinterpret_cast<uintptr_t>(pcm));
    d[d0 + 1].len = kPeriodBytes;
    d[d0 + 1].flags = VIRTQ_DESC_F_NEXT;
    d[d0 + 1].next = static_cast<uint16_t>(d0 + 2);
    d[d0 + 2].addr = virt_to_phys(reinterpret_cast<uintptr_t>(st));
    d[d0 + 2].len = 8;
    d[d0 + 2].flags = VIRTQ_DESC_F_WRITE;
    d[d0 + 2].next = 0;

    uint16_t idx = static_cast<uint16_t>(tx_.avail % tx_.size);
    avail_ring(tx_)[idx] = d0;
    cpu_memory_barrier();
    tx_.avail = static_cast<uint16_t>(tx_.avail + 1);
    *avail_idx(tx_) = tx_.avail;
    tx_busy_[i] = 1;
    posted = true;
  }
  if (posted) {
    cpu_dcache_clean_range(reinterpret_cast<uintptr_t>(tx_.page), PAGE_SIZE);
    cpu_memory_barrier();
    notify(Q_TX);
  }
}

size_t SndHw::space() const { return kRingBytes - ring_used_; }

size_t SndHw::write_frames(const uint8_t* src, size_t bytes) {
  size_t n = bytes;
  if (n > space()) {
    n = space();
  }
  n -= n % kFrameBytes;
  for (size_t i = 0; i < n; i++) {
    size_t tail = (ring_head_ + ring_used_) % kRingBytes;
    ring_[tail] = src[i];
    ring_used_++;
  }
  return n;
}

void SndHw::wake_writer() {
  if (waiter == nullptr) {
    return;
  }
  Thread* t = waiter;
  waiter = nullptr;
  waiter_proc = nullptr;
  /* Retry the blocked write once the ring has space. Completing with 0
   * made userspace treat a full ring as end-of-write and drop samples. */
  thread_complete_io(*t, k_io_block_errno);
  scheduler.wake(*t);
}

void irq_trampoline(void* arg) {
  if (arg != nullptr) {
    static_cast<SndHw*>(arg)->handle_irq();
  }
}

void SndHw::handle_irq() {
  if (mmio_ == nullptr) {
    return;
  }
  uint32_t isr = mmio_read(mmio_, REG_INTERRUPT_STATUS);
  if (isr != 0) {
    mmio_write(mmio_, REG_INTERRUPT_ACK, isr);
  }
  cpu_dcache_invalidate_range(reinterpret_cast<uintptr_t>(event_.page),
                              PAGE_SIZE);
  uint16_t ev_used = *used_idx(event_);
  while (event_.last_used != ev_used) {
    uint16_t slot = static_cast<uint16_t>(event_.last_used % event_.size);
    uint16_t head = static_cast<uint16_t>(used_ring(event_)[slot].id);
    event_.last_used = static_cast<uint16_t>(event_.last_used + 1);
    if (head < event_.size) {
      post_event(head);
    }
  }
  pump_tx();
  wake_writer();
  pollers.wake_all();
}

bool SndHw::init(uintptr_t va, uint32_t slot) {
  mmio_ = reinterpret_cast<volatile uint32_t*>(va);
  irq_ = BOARD_IRQ_VIRTIO_BASE + slot;
  mmio_write(mmio_, REG_STATUS, 0);
  mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_ACK);
  mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER);

  mmio_write(mmio_, REG_DEVICE_FEATURES_SEL, 0);
  (void)mmio_read(mmio_, REG_DEVICE_FEATURES);
  mmio_write(mmio_, REG_DEVICE_FEATURES_SEL, 1);
  (void)mmio_read(mmio_, REG_DEVICE_FEATURES);
  mmio_write(mmio_, REG_DRIVER_FEATURES_SEL, 0);
  mmio_write(mmio_, REG_DRIVER_FEATURES, 0);
  mmio_write(mmio_, REG_DRIVER_FEATURES_SEL, 1);
  mmio_write(mmio_, REG_DRIVER_FEATURES, 1u);

  uint32_t st = mmio_read(mmio_, REG_STATUS) | VIRTIO_STATUS_FEATURES_OK;
  mmio_write(mmio_, REG_STATUS, st);
  if ((mmio_read(mmio_, REG_STATUS) & VIRTIO_STATUS_FEATURES_OK) == 0) {
    mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_FAILED);
    return false;
  }

  if (!setup_queue(Q_CONTROL, ctrl_, kCtrlQueue) ||
      !setup_queue(Q_EVENT, event_, kEventQueue) ||
      !setup_queue(Q_TX, tx_, kTxQueue) || !setup_queue(Q_RX, rx_, kRxQueue)) {
    mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_FAILED);
    return false;
  }

  auto ev = pmm.alloc();
  auto tx = pmm.alloc_contiguous(2);
  auto creq = pmm.alloc();
  auto cresp = pmm.alloc();
  if (!ev || !tx || !creq || !cresp) {
    mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_FAILED);
    return false;
  }
  event_bufs_ = *ev;
  tx_bufs_ = *tx;
  ctrl_req_ = *creq;
  ctrl_resp_ = *cresp;

  st = mmio_read(mmio_, REG_STATUS) | VIRTIO_STATUS_DRIVER_OK;
  mmio_write(mmio_, REG_STATUS, st);

  if (!kfailed(IrqRegistry::register_irq(irq_, irq_trampoline, this,
                                        "virtio-snd"))) {
    Intc::enable_irq(irq_);
    irq_registered_ = true;
  }

  for (uint16_t i = 0; i < event_.size; i++) {
    post_event(i);
  }
  if (!setup_stream()) {
    mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_FAILED);
    return false;
  }
  ready_ = true;
  printf("virtio-snd: pcm0 48000 Hz stereo\n");
  return true;
}

class PcmDevice final : public LoadedDevice {
 public:
  explicit PcmDevice(int flags = 0)
      : LoadedDevice(DAVEOS_PCM0_RDEV, "pcm0", flags) {}

  ~PcmDevice() override {
    if (opened_) {
      IrqSave lock;
      g_open = false;
    }
  }

  [[nodiscard]] KResult<std::unique_ptr<LoadedDevice>> open(
      int flags) const override {
    IrqSave lock;
    if (g_open) {
      return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Busy);
    }
    auto* inst = new (std::nothrow) PcmDevice(flags);
    if (inst == nullptr) {
      return kerr_t<std::unique_ptr<LoadedDevice>>(KError::Nomem);
    }
    inst->opened_ = true;
    g_open = true;
    return std::unique_ptr<LoadedDevice>(inst);
  }

  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override {
    if (len == 0) {
      return int64_t{0};
    }
    if (!g_hw.ready()) {
      return static_cast<int64_t>(len);
    }
    uint8_t tmp[1024];
    size_t done = 0;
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
        return done > 0 ? static_cast<int64_t>(done)
                        : kerr_t<int64_t>(KError::Fault);
      }
      IrqSave lock;
      size_t n = g_hw.write_frames(tmp, chunk);
      g_hw.handle_irq();
      if (n > 0) {
        done += n;
        continue;
      }
      if (done > 0) {
        return static_cast<int64_t>(done);
      }
      if (io_nonblock_now() || scheduler.current == nullptr ||
          Process::current == nullptr) {
        return kerr_t<int64_t>(KError::Again);
      }
      g_hw.waiter = scheduler.current;
      g_hw.waiter_proc = Process::current;
      thread_arm_io_cancel(*scheduler.current, &PcmDevice::cancel_write, this, 0,
                           true);
      scheduler.current->state = THREAD_WAITING;
      return kerr_t<int64_t>(KError::IoBlock);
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

  [[nodiscard]] uint16_t poll(uint16_t events) const override {
    IrqSave lock;
    uint16_t rev = 0;
    if ((events & DAVEOS_POLLOUT) != 0 &&
        (!g_hw.ready() || g_hw.space() >= 4)) {
      rev |= DAVEOS_POLLOUT;
    }
    return rev;
  }

  void poll_subscribe(PollWaiter& w) override {
    IrqSave lock;
    g_hw.pollers.add(&w);
  }

  void poll_unsubscribe(PollWaiter& w) override {
    IrqSave lock;
    g_hw.pollers.remove(&w);
  }

 private:
  static bool cancel_write(Thread* t, void* ctx, int64_t* partial_out) {
    (void)ctx;
    (void)partial_out;
    if (g_hw.waiter == t) {
      g_hw.waiter = nullptr;
      g_hw.waiter_proc = nullptr;
      return true;
    }
    return false;
  }

  bool opened_ = false;
};

}  // namespace

bool virtio_snd_probe() {
  for (uint32_t i = 0; i < BOARD_VIRTIO_MMIO_COUNT; i++) {
    uintptr_t va =
        BOARD_VIRTIO_MMIO_BASE + static_cast<uintptr_t>(i) * BOARD_VIRTIO_MMIO_SIZE;
    auto* mmio = reinterpret_cast<volatile uint32_t*>(va);
    if (mmio_read(mmio, REG_MAGIC) != VIRTIO_MAGIC) {
      continue;
    }
    if (mmio_read(mmio, REG_VERSION) != VIRTIO_VERSION_MODERN) {
      continue;
    }
    if (mmio_read(mmio, REG_DEVICE_ID) != VIRTIO_DEV_SOUND) {
      continue;
    }
    if (!g_hw.init(va, i)) {
      printf("virtio-snd: found device but init failed\n");
      continue;
    }
    return true;
  }
  return false;
}

bool virtio_snd_register() {
  if (g_registered) {
    return true;
  }
  /* Pi has no virtio-sound device. Publishing a dummy /dev/pcm0 would
   * swallow writes and keep the HDMI driver from registering the real one. */
  if (!virtio_snd_probe()) {
    return true;
  }
  auto* proto = new (std::nothrow) PcmDevice();
  if (proto == nullptr) {
    return false;
  }
  if (!DevRegistry::add(std::unique_ptr<LoadedDevice>(proto))) {
    return false;
  }
  g_registered = true;
  return true;
}

void virtio_snd_unregister() {
  if (!g_registered) {
    return;
  }
  DevRegistry::remove(DAVEOS_PCM0_RDEV);
  g_registered = false;
}
