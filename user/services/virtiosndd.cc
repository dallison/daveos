// Userspace virtio-sound driver for QEMU virtio-mmio (/dev/pcm0).
// Runs under /sbin/drvd virtio-snd /sbin/virtiosndd with mediated MMIO,
// DMA grants (zero raw physical addresses in EL0), and an IRQ eventfd.

#include "dma_sync.h"
#include "nic_hw.h"
#include "service.h"

#include "kernel/abi/service_protocol.h"
#include "kernel/dev/pcm_abi.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <signal.h>
#include <unistd.h>

namespace {

using namespace daveos::service;
using namespace daveos::service::nic;

constexpr uint32_t kVirtioMagic = 0x74726976u;
constexpr uint32_t kVirtioVersion = 2u;
constexpr uint32_t kVirtioDevSound = 25u;
constexpr uint32_t kSlotCount = 32u;

constexpr uint32_t kStatusAck = 1u;
constexpr uint32_t kStatusDriver = 2u;
constexpr uint32_t kStatusDriverOk = 4u;
constexpr uint32_t kStatusFeaturesOk = 8u;
constexpr uint32_t kStatusFailed = 128u;

constexpr uint32_t kRegMagic = 0x000u;
constexpr uint32_t kRegVersion = 0x004u;
constexpr uint32_t kRegDeviceId = 0x008u;
constexpr uint32_t kRegDevFeatures = 0x010u;
constexpr uint32_t kRegDevFeaturesSel = 0x014u;
constexpr uint32_t kRegDrvFeatures = 0x020u;
constexpr uint32_t kRegDrvFeaturesSel = 0x024u;
constexpr uint32_t kRegQueueSel = 0x030u;
constexpr uint32_t kRegQueueNumMax = 0x034u;
constexpr uint32_t kRegQueueNum = 0x038u;
constexpr uint32_t kRegQueueReady = 0x044u;
constexpr uint32_t kRegQueueNotify = 0x050u;
constexpr uint32_t kRegIntStatus = 0x060u;
constexpr uint32_t kRegIntAck = 0x064u;
constexpr uint32_t kRegStatus = 0x070u;
constexpr uint32_t kRegQueueDescLo = 0x080u;
constexpr uint32_t kRegQueueDrvLo = 0x090u;
constexpr uint32_t kRegQueueDevLo = 0x0a0u;
constexpr uint32_t kRegConfig = 0x100u;

constexpr uint16_t kDescNext = 1u;
constexpr uint16_t kDescWrite = 2u;

constexpr uint32_t kQControl = 0u;
constexpr uint32_t kQEvent = 1u;
constexpr uint32_t kQTx = 2u;
constexpr uint32_t kQRx = 3u;

constexpr uint32_t kSndRPcmInfo = 0x0100u;
constexpr uint32_t kSndRPcmSetParams = 0x0101u;
constexpr uint32_t kSndRPcmPrepare = 0x0102u;
constexpr uint32_t kSndRPcmStart = 0x0104u;
constexpr uint32_t kSndSOk = 0x8000u;
constexpr uint8_t kSndFmtS16 = 5u;
constexpr uint8_t kSndRate48000 = 7u;
constexpr uint8_t kSndDirOutput = 0u;

constexpr uint32_t kRate = 48000u;
constexpr uint16_t kChannels = 2u;
constexpr uint32_t kFrameBytes = kChannels * sizeof(int16_t);
constexpr uint32_t kPeriodBytes = 512u * kFrameBytes;
constexpr size_t kPage = 4096u;
constexpr uint16_t kQueueSize = 8u;
constexpr uint16_t kTxSlots = kQueueSize / 2;
constexpr uint32_t kBufferBytes = kPeriodBytes * kTxSlots;

struct VirtqDesc {
  uint64_t addr;
  uint32_t len;
  uint16_t flags;
  uint16_t next;
};

struct VirtqAvail {
  uint16_t flags;
  uint16_t idx;
  uint16_t ring[kQueueSize];
};

struct VirtqUsedElem {
  uint32_t id;
  uint32_t len;
};

struct VirtqUsed {
  uint16_t flags;
  uint16_t idx;
  VirtqUsedElem ring[kQueueSize];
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

struct SndPcmSetParams {
  uint32_t code;
  uint32_t stream_id;
  uint32_t buffer_bytes;
  uint32_t period_bytes;
  uint32_t features;
  uint8_t channels;
  uint8_t format;
  uint8_t rate;
  uint8_t padding;
};

struct alignas(4096) QueueLayout {
  VirtqDesc desc[kQueueSize];
  // Do not share cache lines between CPU and device writers.
  alignas(128) VirtqAvail avail;
  alignas(128) VirtqUsed used;
  alignas(128) uint8_t req[256];
  alignas(128) uint8_t resp[512];
};

static_assert(sizeof(QueueLayout) <= kPage);

struct TxStatus {
  uint32_t code;
  uint32_t latency_bytes;
};
static_assert(sizeof(TxStatus) == 8);

// Each descriptor pair owns one DMA page until its used-ring entry arrives.
// virtio_snd_pcm_xfer is just the stream ID; any padding before the PCM
// would be played as samples. The second descriptor is device-writable.
struct alignas(4096) TxBuffer {
  uint32_t stream_id;
  uint8_t pcm[kPeriodBytes];
  alignas(128) TxStatus status;
};
static_assert(offsetof(TxBuffer, pcm) == 4 && sizeof(TxBuffer) == kPage);

volatile sig_atomic_t g_stop = 0;
void on_term(int) { g_stop = 1; }

class VirtioSndDriver {
 public:
  bool init(int service_fd) {
    fd_ = service_fd;
    if (!find_slot()) return false;
    if (!negotiate()) return false;

    void* data_mem = nullptr;
    if (!dma_alloc(fd_, kPage, ctrl_handle_, ctrl_mem_) ||
        !dma_alloc(fd_, kPage, event_handle_, event_mem_) ||
        !dma_alloc(fd_, kPage, tx_handle_, tx_mem_) ||
        !dma_alloc(fd_, kPage, rx_handle_, rx_mem_) ||
        !dma_alloc(fd_, kTxSlots * sizeof(TxBuffer), data_handle_, data_mem)) {
      return false;
    }
    buffers_ = static_cast<TxBuffer*>(data_mem);
    ctrl_ = static_cast<QueueLayout*>(ctrl_mem_);
    event_ = static_cast<QueueLayout*>(event_mem_);
    tx_ = static_cast<QueueLayout*>(tx_mem_);
    rx_ = static_cast<QueueLayout*>(rx_mem_);
    std::memset(ctrl_, 0, kPage);
    std::memset(event_, 0, kPage);
    std::memset(tx_, 0, kPage);
    std::memset(rx_, 0, kPage);

    if (!setup_queue(kQControl, ctrl_handle_, ctrl_, true) ||
        !setup_queue(kQEvent, event_handle_, event_, false) ||
        !setup_queue(kQTx, tx_handle_, tx_, false) ||
        !setup_queue(kQRx, rx_handle_, rx_, false)) {
      return false;
    }
    for (uint16_t i = 0; i < kTxSlots; ++i) {
      const uint16_t head = 2 * i;
      const uint32_t base = i * sizeof(TxBuffer);
      const uint32_t desc = offsetof(QueueLayout, desc) + head * sizeof(VirtqDesc);
      if (!dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_DMA, data_handle_, base,
                    DAVEOS_NIC_ADDR_DST_DMA, tx_handle_, desc) ||
          !dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_DMA, data_handle_,
                    base + offsetof(TxBuffer, status), DAVEOS_NIC_ADDR_DST_DMA,
                    tx_handle_, desc + sizeof(VirtqDesc))) return false;
      tx_->desc[head].flags = kDescNext;
      tx_->desc[head].next = head + 1;
      tx_->desc[head + 1].len = sizeof(TxStatus);
      tx_->desc[head + 1].flags = kDescWrite;
    }
    dma_sync_for_device(tx_, kPage);

    if (!irq_attach(fd_, slot_, irq_fd_)) return false;
    if (!wr32(fd_, slot_, kRegStatus,
              kStatusAck | kStatusDriver | kStatusFeaturesOk | kStatusDriverOk))
      return false;

    if (!configure_stream()) return false;
    std::fprintf(stderr, "virtiosndd: slot %u, stream %u ready (%u Hz, %u ch)\n",
                 slot_, stream_id_, kRate, kChannels);
    return true;
  }

  ~VirtioSndDriver() {
    if (fd_ >= 0 && slot_ < kSlotCount) (void)wr32(fd_, slot_, kRegStatus, 0);
    if (irq_fd_ >= 0) close(irq_fd_);
  }

  bool send_pcm(const void* data, size_t len) {
    const auto* src = static_cast<const uint8_t*>(data);
    while (len > 0) {
      // Backpressure only when the entire playback window is in flight.
      uint16_t slot = 0;
      for (;;) {
        if (!reclaim_tx()) return false;
        for (slot = 0; slot < kTxSlots && busy_[slot]; ++slot) {}
        if (slot < kTxSlots) break;
        if (!wait_irq()) return false;
      }
      const uint32_t chunk = len > kPeriodBytes ? kPeriodBytes : len;
      auto& buf = buffers_[slot];
      buf.stream_id = stream_id_;
      std::memcpy(buf.pcm, src, chunk);
      buf.status.code = 0;
      dma_sync_for_device(&buf, offsetof(TxBuffer, status) + sizeof(TxStatus));

      const uint16_t head = 2 * slot;
      tx_->desc[head].len = sizeof(buf.stream_id) + chunk;
      dma_sync_for_device(&tx_->desc[head], sizeof(VirtqDesc));
      busy_[slot] = true;
      if (!submit(kQTx, tx_, head, tx_avail_)) return false;
      src += chunk;
      len -= chunk;
    }
    return true;
  }

 private:
  bool find_slot() {
    for (uint32_t i = 0; i < kSlotCount; ++i) {
      uint32_t magic = 0, ver = 0, dev = 0;
      if (!rd32(fd_, i, kRegMagic, magic) || magic != kVirtioMagic) continue;
      if (!rd32(fd_, i, kRegVersion, ver) || ver != kVirtioVersion) continue;
      if (!rd32(fd_, i, kRegDeviceId, dev) || dev != kVirtioDevSound) continue;
      slot_ = i;
      return true;
    }
    return false;
  }

  bool negotiate() {
    if (!wr32(fd_, slot_, kRegStatus, 0)) return false;
    if (!wr32(fd_, slot_, kRegStatus, kStatusAck)) return false;
    if (!wr32(fd_, slot_, kRegStatus, kStatusAck | kStatusDriver)) return false;

    uint32_t feat1 = 0;
    if (!wr32(fd_, slot_, kRegDevFeaturesSel, 1) ||
        !rd32(fd_, slot_, kRegDevFeatures, feat1) || (feat1 & 1u) == 0) {
      return false;
    }
    if (!wr32(fd_, slot_, kRegDrvFeaturesSel, 0) ||
        !wr32(fd_, slot_, kRegDrvFeatures, 0) ||
        !wr32(fd_, slot_, kRegDrvFeaturesSel, 1) ||
        !wr32(fd_, slot_, kRegDrvFeatures, 1u)) {
      return false;
    }
    uint32_t st = kStatusAck | kStatusDriver | kStatusFeaturesOk;
    if (!wr32(fd_, slot_, kRegStatus, st)) return false;
    uint32_t got = 0;
    if (!rd32(fd_, slot_, kRegStatus, got) || (got & kStatusFeaturesOk) == 0) {
      (void)wr32(fd_, slot_, kRegStatus, kStatusFailed);
      return false;
    }
    return true;
  }

  bool write_addr_reg(uint32_t reg_lo, uint32_t handle, uint32_t off) {
    return dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_DMA, handle, off,
                    DAVEOS_NIC_ADDR_DST_MMIO, slot_, reg_lo, 0) &&
           dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_DMA, handle, off,
                    DAVEOS_NIC_ADDR_DST_MMIO, slot_, reg_lo + 4, 32);
  }

  bool setup_queue(uint32_t qidx, uint32_t handle, QueueLayout* q,
                   bool pre_ctrl) {
    uint32_t qmax = 0;
    if (!wr32(fd_, slot_, kRegQueueSel, qidx) ||
        !rd32(fd_, slot_, kRegQueueNumMax, qmax) || qmax < kQueueSize) {
      return false;
    }
    if (!wr32(fd_, slot_, kRegQueueNum, kQueueSize)) return false;
    if (!write_addr_reg(kRegQueueDescLo, handle, offsetof(QueueLayout, desc)) ||
        !write_addr_reg(kRegQueueDrvLo, handle, offsetof(QueueLayout, avail)) ||
        !write_addr_reg(kRegQueueDevLo, handle, offsetof(QueueLayout, used))) {
      return false;
    }
    if (pre_ctrl) {
      if (!dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_DMA, handle,
                    offsetof(QueueLayout, req), DAVEOS_NIC_ADDR_DST_DMA, handle,
                    offsetof(QueueLayout, desc[0].addr)) ||
          !dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_DMA, handle,
                    offsetof(QueueLayout, resp), DAVEOS_NIC_ADDR_DST_DMA,
                    handle, offsetof(QueueLayout, desc[1].addr))) {
        return false;
      }
    }
    dma_sync_for_device(q, kPage);
    return wr32(fd_, slot_, kRegQueueReady, 1);
  }

  bool submit(uint32_t qidx, QueueLayout* q, uint16_t head, uint16_t& avail) {
    q->avail.ring[avail % kQueueSize] = head;
    __atomic_store_n(&q->avail.idx, ++avail, __ATOMIC_RELEASE);
    dma_sync_for_device(&q->avail, sizeof(q->avail));
    return wr32(fd_, slot_, kRegQueueNotify, qidx);
  }

  bool wait_irq() {
    pollfd fds[] = {{irq_fd_, POLLIN, 0}, {fd_, 0, 0}};
    if (poll(fds, 2, 2000) <= 0 || fds[1].revents || !(fds[0].revents & POLLIN))
      return false;
    uint64_t count;
    uint32_t status;
    // Clear the device's level interrupt before rearming the kernel grant.
    return read(irq_fd_, &count, sizeof(count)) == sizeof(count) &&
           rd32(fd_, slot_, kRegIntStatus, status) &&
           (!status || wr32(fd_, slot_, kRegIntAck, status)) &&
           irq_ack(fd_, slot_);
  }

  bool reclaim_tx() {
    dma_sync_for_cpu(&tx_->used, sizeof(tx_->used));
    const uint16_t used = __atomic_load_n(&tx_->used.idx, __ATOMIC_ACQUIRE);
    while (tx_used_ != used) {
      const auto& entry = tx_->used.ring[tx_used_ % kQueueSize];
      const uint32_t head = entry.id;
      if (head >= kQueueSize || head % 2 || !busy_[head / 2] ||
          entry.len < sizeof(TxStatus)) return false;
      auto& status = buffers_[head / 2].status;
      dma_sync_for_cpu(&status, sizeof(status));
      if (status.code != kSndSOk) return false;
      busy_[head / 2] = false;
      ++tx_used_;
    }
    return true;
  }

  bool ctrl_cmd(const void* req, size_t req_len, void* resp, size_t resp_len) {
    std::memcpy(ctrl_->req, req, req_len);
    std::memset(ctrl_->resp, 0, resp_len);
    ctrl_->desc[0].len = static_cast<uint32_t>(req_len);
    ctrl_->desc[0].flags = kDescNext;
    ctrl_->desc[0].next = 1;
    ctrl_->desc[1].len = static_cast<uint32_t>(resp_len);
    ctrl_->desc[1].flags = kDescWrite;
    ctrl_->desc[1].next = 0;
    dma_sync_for_device(ctrl_, kPage);
    if (!submit(kQControl, ctrl_, 0, ctrl_avail_)) return false;
    for (;;) {
      dma_sync_for_cpu(&ctrl_->used, sizeof(ctrl_->used));
      if (__atomic_load_n(&ctrl_->used.idx, __ATOMIC_ACQUIRE) == ctrl_avail_) break;
      if (!wait_irq()) return false;
    }
    dma_sync_for_cpu(ctrl_->resp, resp_len);
    std::memcpy(resp, ctrl_->resp, resp_len);
    return true;
  }

  bool configure_stream() {
    uint32_t streams = 0;
    if (!rd32(fd_, slot_, kRegConfig + 4, streams) || streams == 0)
      return false;
    if (streams > 8) streams = 8;

    struct {
      uint32_t code;
      uint32_t start_id;
      uint32_t count;
      uint32_t size;
    } info_req{kSndRPcmInfo, 0, streams, sizeof(SndPcmInfo)};
    uint8_t info_resp[4 + 8 * sizeof(SndPcmInfo)]{};
    if (!ctrl_cmd(&info_req, sizeof(info_req), info_resp,
                  4 + streams * sizeof(SndPcmInfo)))
      return false;
    uint32_t status = 0;
    std::memcpy(&status, info_resp, 4);
    if (status != kSndSOk) return false;

    bool found = false;
    for (uint32_t i = 0; i < streams; ++i) {
      SndPcmInfo info{};
      std::memcpy(&info, info_resp + 4 + i * sizeof(SndPcmInfo), sizeof(info));
      if (info.direction == kSndDirOutput) {
        stream_id_ = i;
        found = true;
        break;
      }
    }
    if (!found) return false;

    SndPcmSetParams sp{};
    sp.code = kSndRPcmSetParams;
    sp.stream_id = stream_id_;
    sp.buffer_bytes = kBufferBytes;
    sp.period_bytes = kPeriodBytes;
    sp.channels = static_cast<uint8_t>(kChannels);
    sp.format = kSndFmtS16;
    sp.rate = kSndRate48000;
    uint32_t resp = 0;
    if (!ctrl_cmd(&sp, sizeof(sp), &resp, sizeof(resp)) || resp != kSndSOk)
      return false;

    uint32_t prep[2] = {kSndRPcmPrepare, stream_id_};
    if (!ctrl_cmd(prep, sizeof(prep), &resp, sizeof(resp)) || resp != kSndSOk)
      return false;

    uint32_t start[2] = {kSndRPcmStart, stream_id_};
    if (!ctrl_cmd(start, sizeof(start), &resp, sizeof(resp)) || resp != kSndSOk)
      return false;

    return true;
  }

  int fd_ = -1;
  int irq_fd_ = -1;
  uint32_t slot_ = kSlotCount;
  uint32_t stream_id_ = 0;
  uint32_t ctrl_handle_ = 0, event_handle_ = 0, tx_handle_ = 0, rx_handle_ = 0,
           data_handle_ = 0;
  void* ctrl_mem_ = nullptr;
  void* event_mem_ = nullptr;
  void* tx_mem_ = nullptr;
  void* rx_mem_ = nullptr;
  TxBuffer* buffers_ = nullptr;
  QueueLayout* ctrl_ = nullptr;
  QueueLayout* event_ = nullptr;
  QueueLayout* tx_ = nullptr;
  QueueLayout* rx_ = nullptr;
  uint16_t ctrl_avail_ = 0;
  uint16_t tx_avail_ = 0, tx_used_ = 0;
  bool busy_[kTxSlots]{};
};

}  // namespace

int main() {
  struct sigaction sa{};
  sa.sa_handler = on_term;
  sigaction(SIGTERM, &sa, nullptr);
  sigaction(SIGINT, &sa, nullptr);

  Endpoint ep(daveos::service::kEndpointFd);
  if (!ep.ok()) {
    std::fprintf(stderr, "virtiosndd: attach failed: %s\n", strerror(errno));
    return 1;
  }

  VirtioSndDriver snd;
  const bool hw_ready = snd.init(daveos::service::kEndpointFd);
  // Also ready on a headless boot without -device virtio-sound-device:
  // no respawn loop, and any open/write returns ENXIO.
  daveos::service::notify_ready();

  while (!g_stop) {
    const Request* req = ep.next();
    if (!req) break;
    if (req->body_case() == Request::kCancelFieldNumber) continue;
    if (!hw_ready) {
      if (!ep.reply(*req, -ENXIO)) break;
      continue;
    }

    if (req->body_case() == Request::kWriteFieldNumber) {
      const uint8_t* data = ep.payload();
      const size_t len = req->payload_size();
      if (len % kFrameBytes) {
        if (!ep.reply(*req, -EINVAL)) break;
        continue;
      }
      if (!snd.send_pcm(data, len)) {
        // On a timeout the device may still own DMA buffers. Reset it
        // before drvd starts a fresh generation instead of reusing them.
        (void)ep.reply(*req, -EIO);
        return 1;
      }
      if (!ep.reply_written(*req, len)) break;
    } else if (req->body_case() == Request::kDriverIoFieldNumber) {
      const auto& io = req->driver_io();
      const uint32_t op = io.op();
      if (op == DAVEOS_PCM_GET_PARAMS) {
        if (!ep.reply(*req, 0, [](Reply& rep) {
              auto* m = rep.mutable_driver_io();
              m->set_arg0(kRate);
              m->set_arg1(kChannels);
              m->set_arg2(DAVEOS_PCM_FORMAT_S16LE);
            }))
          break;
      } else if (op == DAVEOS_PCM_SET_PARAMS) {
        if (io.arg0() != kRate || io.arg1() != kChannels ||
            io.arg2() != DAVEOS_PCM_FORMAT_S16LE) {
          if (!ep.reply(*req, -EINVAL)) break;
        } else {
          if (!ep.reply(*req, 0, [](Reply& rep) {
                auto* m = rep.mutable_driver_io();
                m->set_arg0(kRate);
                m->set_arg1(kChannels);
                m->set_arg2(DAVEOS_PCM_FORMAT_S16LE);
              }))
            break;
        }
      } else {
        if (!ep.reply(*req, -ENOTSUP)) break;
      }
    } else {
      if (!ep.reply(*req, 0)) break;
    }
  }
  return 0;
}
