// Userspace virtio-blk driver for QEMU virt. Uses mediated virtio-mmio
// registers, DMA_ALLOC queue/data buffers, and an IRQ eventfd.
#include "nic_hw.h"
#include "service.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <unistd.h>

namespace {

using namespace daveos::service;
using namespace daveos::service::nic;

constexpr uint32_t kMagic = 0x74726976u;
constexpr uint32_t kVersionModern = 2;
constexpr uint32_t kDevBlk = 2;

constexpr uint32_t kRegMagic = 0x000, kRegVersion = 0x004, kRegDeviceId = 0x008;
constexpr uint32_t kRegDevFeatures = 0x010, kRegDevFeaturesSel = 0x014;
constexpr uint32_t kRegDrvFeatures = 0x020, kRegDrvFeaturesSel = 0x024;
constexpr uint32_t kRegQueueSel = 0x030, kRegQueueNumMax = 0x034;
constexpr uint32_t kRegQueueNum = 0x038, kRegQueueReady = 0x044;
constexpr uint32_t kRegQueueNotify = 0x050;
constexpr uint32_t kRegIrqStatus = 0x060, kRegIrqAck = 0x064;
constexpr uint32_t kRegStatus = 0x070;
constexpr uint32_t kRegQueueDescLo = 0x080, kRegQueueDrvLo = 0x090;
constexpr uint32_t kRegQueueDevLo = 0x0a0;
constexpr uint32_t kRegConfig = 0x100;

constexpr uint32_t kStatusAck = 1, kStatusDriver = 2, kStatusDriverOk = 4;
constexpr uint32_t kStatusFeaturesOk = 8, kStatusFailed = 128;
constexpr uint32_t kFeatRo = 1u << 5;
constexpr uint32_t kFeatFlush = 1u << 9;

constexpr uint32_t kBlkIn = 0, kBlkOut = 1, kBlkFlush = 4;
constexpr uint16_t kDescNext = 1, kDescWrite = 2;
constexpr uint16_t kQueueSize = 64;
constexpr size_t kPage = 4096;
constexpr size_t kSectorSize = 512;

struct Desc {
  uint64_t addr;
  uint32_t len;
  uint16_t flags;
  uint16_t next;
};
struct Avail {
  uint16_t flags;
  uint16_t idx;
  uint16_t ring[kQueueSize];
  uint16_t used_event;
};
struct UsedElem {
  uint32_t id;
  uint32_t len;
};
struct Used {
  uint16_t flags;
  uint16_t idx;
  UsedElem ring[kQueueSize];
  uint16_t avail_event;
};
struct BlkHdr {
  uint32_t type;
  uint32_t reserved;
  uint64_t sector;
};
struct QueueLayout {
  Desc desc[kQueueSize];
  Avail avail;
  uint8_t pad[2];
  Used used;
  BlkHdr hdr;
  uint8_t status;
};
static_assert(sizeof(QueueLayout) <= kPage);

class VirtioBlkDriver {
 public:
  bool init(int fd) {
    fd_ = fd;
    if (!find_device()) {
      std::fprintf(stderr, "virtioblkd: no virtio-blk device\n");
      return false;
    }
    if (!negotiate()) {
      std::fprintf(stderr, "virtioblkd: feature negotiation failed\n");
      return false;
    }
    void* q_va = nullptr;
    void* data_va = nullptr;
    if (!dma_alloc(fd_, kPage, &q_handle_, &q_va) ||
        !dma_alloc(fd_, DAVEOS_BLK_MAX_IO, &data_handle_, &data_va)) {
      std::fprintf(stderr, "virtioblkd: dma alloc failed\n");
      return false;
    }
    q_ = static_cast<QueueLayout*>(q_va);
    data_ = static_cast<uint8_t*>(data_va);
    std::memset(q_, 0, kPage);
    if (!setup_queue()) {
      std::fprintf(stderr, "virtioblkd: queue setup failed\n");
      return false;
    }
    if (!irq_attach(fd_, slot_, &irq_fd_)) {
      std::fprintf(stderr, "virtioblkd: irq attach failed\n");
      return false;
    }
    if (!wr32(fd_, slot_, kRegStatus,
              kStatusAck | kStatusDriver | kStatusFeaturesOk | kStatusDriverOk)) {
      return false;
    }
    DaveosServiceBlkAnnounce an{};
    an.sectors = sectors_;
    an.flags = (read_only_ ? DAVEOS_BLK_FLAG_RO : 0u) |
               (flush_ok_ ? DAVEOS_BLK_FLAG_FLUSH : 0u);
    if (!ioctl_cmd(fd_, DAVEOS_SERVICE_IOC_BLK_ANNOUNCE, &an)) {
      std::fprintf(stderr, "virtioblkd: announce failed\n");
      return false;
    }
    std::printf("virtioblkd: slot %u, %u sectors%s\n", slot_, sectors_,
                read_only_ ? " (ro)" : "");
    return true;
  }

  ~VirtioBlkDriver() {
    if (irq_fd_ >= 0) close(irq_fd_);
  }

  int32_t handle_io(Endpoint& ep, const Request& req) {
    if (req.body_case() != Request::kDriverIoFieldNumber) return -EINVAL;
    const auto& io = req.driver_io();
    if (io.op() == DAVEOS_BLK_FLUSH) {
      if (!flush_ok_) return ep.reply(req, 0) ? 0 : -EIO;
      return submit_flush() ? (ep.reply(req, 0) ? 0 : -EIO)
                            : (ep.reply(req, -EIO), -EIO);
    }
    const uint64_t off = io.offset();
    const uint32_t size = io.size();
    if ((off % kSectorSize) != 0 || (size % kSectorSize) != 0 ||
        size == 0 || size > DAVEOS_BLK_MAX_IO) {
      ep.reply(req, -EINVAL);
      return -EINVAL;
    }
    const uint64_t sector = off / kSectorSize;
    const uint32_t count = size / kSectorSize;
    if (sector >= sectors_ || count > sectors_ - sector) {
      ep.reply(req, -EINVAL);
      return -EINVAL;
    }
    if (io.op() == DAVEOS_BLK_READ) {
      if (!submit_xfer(sector, size, false)) {
        ep.reply(req, -EIO);
        return -EIO;
      }
      ep.reply_data(req, size, [&](uint8_t* dst) { std::memcpy(dst, data_, size); });
      return 0;
    }
    if (io.op() == DAVEOS_BLK_WRITE) {
      if (read_only_) {
        ep.reply(req, -EPERM);
        return -EPERM;
      }
      if (req.payload_size() < size) {
        ep.reply(req, -EINVAL);
        return -EINVAL;
      }
      std::memcpy(data_, ep.payload(), size);
      if (!submit_xfer(sector, size, true)) {
        ep.reply(req, -EIO);
        return -EIO;
      }
      ep.reply(req, 0);
      return 0;
    }
    ep.reply(req, -EINVAL);
    return -EINVAL;
  }

 private:
  bool find_device() {
    for (uint32_t i = 0; i < 32; ++i) {
      uint32_t magic = 0, ver = 0, dev = 0;
      if (!rd32(fd_, i, kRegMagic, &magic)) break;
      if (magic != kMagic) continue;
      if (!rd32(fd_, i, kRegVersion, &ver) || ver != kVersionModern) continue;
      if (!rd32(fd_, i, kRegDeviceId, &dev) || dev != kDevBlk) continue;
      slot_ = i;
      return true;
    }
    return false;
  }

  bool negotiate() {
    if (!wr32(fd_, slot_, kRegStatus, 0)) return false;
    if (!wr32(fd_, slot_, kRegStatus, kStatusAck)) return false;
    if (!wr32(fd_, slot_, kRegStatus, kStatusAck | kStatusDriver)) return false;

    uint32_t feat0 = 0, feat1 = 0;
    if (!wr32(fd_, slot_, kRegDevFeaturesSel, 0) ||
        !rd32(fd_, slot_, kRegDevFeatures, &feat0)) return false;
    if (!wr32(fd_, slot_, kRegDevFeaturesSel, 1) ||
        !rd32(fd_, slot_, kRegDevFeatures, &feat1)) return false;
    if ((feat1 & 1u) == 0) return false;  // VIRTIO_F_VERSION_1

    read_only_ = (feat0 & kFeatRo) != 0;
    flush_ok_ = (feat0 & kFeatFlush) != 0;
    uint32_t accept0 = flush_ok_ ? kFeatFlush : 0u;
    if (!wr32(fd_, slot_, kRegDrvFeaturesSel, 0) ||
        !wr32(fd_, slot_, kRegDrvFeatures, accept0)) return false;
    if (!wr32(fd_, slot_, kRegDrvFeaturesSel, 1) ||
        !wr32(fd_, slot_, kRegDrvFeatures, 1u)) return false;

    uint32_t st = kStatusAck | kStatusDriver | kStatusFeaturesOk;
    if (!wr32(fd_, slot_, kRegStatus, st)) return false;
    uint32_t got = 0;
    if (!rd32(fd_, slot_, kRegStatus, &got) || (got & kStatusFeaturesOk) == 0) {
      wr32(fd_, slot_, kRegStatus, kStatusFailed);
      return false;
    }
    uint32_t cap_lo = 0, cap_hi = 0;
    if (!rd32(fd_, slot_, kRegConfig, &cap_lo) ||
        !rd32(fd_, slot_, kRegConfig + 4, &cap_hi)) return false;
    uint64_t cap = (static_cast<uint64_t>(cap_hi) << 32) | cap_lo;
    if (cap == 0 || cap > UINT32_MAX) return false;
    sectors_ = static_cast<uint32_t>(cap);
    return true;
  }

  bool write_addr_reg(uint32_t reg_lo, uint32_t handle, uint32_t off) {
    return dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_DMA, handle, off,
                    DAVEOS_NIC_ADDR_DST_MMIO, slot_, reg_lo, 0) &&
           dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_DMA, handle, off,
                    DAVEOS_NIC_ADDR_DST_MMIO, slot_, reg_lo + 4, 32);
  }

  bool setup_queue() {
    uint32_t qmax = 0;
    if (!wr32(fd_, slot_, kRegQueueSel, 0) ||
        !rd32(fd_, slot_, kRegQueueNumMax, &qmax) || qmax < kQueueSize) {
      return false;
    }
    if (!wr32(fd_, slot_, kRegQueueNum, kQueueSize)) return false;
    if (!write_addr_reg(kRegQueueDescLo, q_handle_, offsetof(QueueLayout, desc)) ||
        !write_addr_reg(kRegQueueDrvLo, q_handle_, offsetof(QueueLayout, avail)) ||
        !write_addr_reg(kRegQueueDevLo, q_handle_, offsetof(QueueLayout, used))) {
      return false;
    }
    // Pre-program the three static descriptor addresses.
    if (!dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_DMA, q_handle_,
                  offsetof(QueueLayout, hdr), DAVEOS_NIC_ADDR_DST_DMA,
                  q_handle_, offsetof(QueueLayout, desc[0].addr)) ||
        !dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_DMA, data_handle_, 0,
                  DAVEOS_NIC_ADDR_DST_DMA, q_handle_,
                  offsetof(QueueLayout, desc[1].addr)) ||
        !dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_DMA, q_handle_,
                  offsetof(QueueLayout, status), DAVEOS_NIC_ADDR_DST_DMA,
                  q_handle_, offsetof(QueueLayout, desc[2].addr))) {
      return false;
    }
    dma_sync_for_device(q_, kPage);
    return wr32(fd_, slot_, kRegQueueReady, 1);
  }

  bool wait_used(uint16_t before) {
    for (;;) {
      dma_sync_for_cpu(&q_->used, sizeof(q_->used));
      if (__atomic_load_n(&q_->used.idx, __ATOMIC_ACQUIRE) != before) {
        last_used_ = q_->used.idx;
        return true;
      }
      pollfd pfd{irq_fd_, POLLIN, 0};
      int r = poll(&pfd, 1, 5000);
      if (r <= 0) return false;
      uint64_t val = 0;
      (void)read(irq_fd_, &val, sizeof(val));
      uint32_t isr = 0;
      if (rd32(fd_, slot_, kRegIrqStatus, &isr) && isr) {
        (void)wr32(fd_, slot_, kRegIrqAck, isr);
      }
      (void)irq_ack(fd_, slot_);
    }
  }

  bool submit_xfer(uint64_t sector, uint32_t size, bool write) {
    q_->hdr.type = write ? kBlkOut : kBlkIn;
    q_->hdr.reserved = 0;
    q_->hdr.sector = sector;
    q_->status = 0xff;

    q_->desc[0].len = sizeof(BlkHdr);
    q_->desc[0].flags = kDescNext;
    q_->desc[0].next = 1;

    q_->desc[1].len = size;
    q_->desc[1].flags = kDescNext | (write ? 0 : kDescWrite);
    q_->desc[1].next = 2;

    q_->desc[2].len = 1;
    q_->desc[2].flags = kDescWrite;
    q_->desc[2].next = 0;

    if (write) dma_sync_for_device(data_, size);
    dma_sync_for_device(&q_->hdr, sizeof(q_->hdr));
    dma_sync_for_device(&q_->status, 1);
    dma_sync_for_device(q_->desc, 3 * sizeof(Desc));

    const uint16_t before = last_used_;
    q_->avail.ring[avail_idx_ % kQueueSize] = 0;
    __atomic_store_n(&q_->avail.idx, ++avail_idx_, __ATOMIC_RELEASE);
    dma_sync_for_device(&q_->avail, sizeof(q_->avail));

    if (!wr32(fd_, slot_, kRegQueueNotify, 0)) return false;
    if (!wait_used(before)) return false;
    dma_sync_for_cpu(&q_->status, 1);
    if (!write) dma_sync_for_cpu(data_, size);
    return q_->status == 0;
  }

  bool submit_flush() {
    q_->hdr.type = kBlkFlush;
    q_->hdr.reserved = 0;
    q_->hdr.sector = 0;
    q_->status = 0xff;

    q_->desc[0].len = sizeof(BlkHdr);
    q_->desc[0].flags = kDescNext;
    q_->desc[0].next = 2;

    q_->desc[2].len = 1;
    q_->desc[2].flags = kDescWrite;
    q_->desc[2].next = 0;

    dma_sync_for_device(&q_->hdr, sizeof(q_->hdr));
    dma_sync_for_device(&q_->status, 1);
    dma_sync_for_device(q_->desc, 3 * sizeof(Desc));

    const uint16_t before = last_used_;
    q_->avail.ring[avail_idx_ % kQueueSize] = 0;
    __atomic_store_n(&q_->avail.idx, ++avail_idx_, __ATOMIC_RELEASE);
    dma_sync_for_device(&q_->avail, sizeof(q_->avail));

    if (!wr32(fd_, slot_, kRegQueueNotify, 0)) return false;
    if (!wait_used(before)) return false;
    dma_sync_for_cpu(&q_->status, 1);
    return q_->status == 0;
  }

  int fd_ = -1;
  int irq_fd_ = -1;
  uint32_t slot_ = 0;
  uint32_t sectors_ = 0;
  bool read_only_ = false;
  bool flush_ok_ = false;
  uint32_t q_handle_ = 0;
  uint32_t data_handle_ = 0;
  QueueLayout* q_ = nullptr;
  uint8_t* data_ = nullptr;
  uint16_t avail_idx_ = 0;
  uint16_t last_used_ = 0;
};

}  // namespace

int serve_virtio_blk(int endpoint, int ready) {
  Endpoint ep(endpoint);
  if (!ep.ok()) return 1;
  VirtioBlkDriver drv;
  if (!drv.init(endpoint)) return 1;
  if (ready >= 0) {
    if (write(ready, "1", 1) != 1) return 1;
    close(ready);
  } else {
    daveos::service::notify_ready();
  }
  while (const Request* req = ep.next()) {
    if (req->body_case() == Request::kCancelFieldNumber) continue;
    drv.handle_io(ep, *req);
  }
  return 0;
}

#ifndef DAVEOS_EXT4_BOOT
int main() {
  return serve_virtio_blk(daveos::service::kEndpointFd, -1);
}
#endif
