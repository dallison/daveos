/*
 * Userspace virtio-net driver for QEMU virt. The RX and TX DMA pools
 * belong only to this driver. Copy bare Ethernet frames
 * over a separate Subspace pair so netd can restart during DMA.
 */

#include "net_peer.h"
#include "nic_hw.h"
#include "service.h"

#include <cerrno>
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
constexpr uint32_t kDevNet = 1;

/* Byte offsets (mediated MMIO is byte-addressed; the kernel driver used
 * word indices over a direct mapping). */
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
constexpr uint32_t kFeatMac = 1u << 5, kFeatMrgRxbuf = 1u << 15;
constexpr uint16_t kDescWrite = 2;

constexpr uint16_t kQueueSize = 128;
constexpr uint16_t kRxRing = 16;
constexpr uint16_t kTxRing = 16; /* TX frames in flight simultaneously */
constexpr size_t kPage = 4096;
constexpr size_t kMinWire = 60;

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
struct Queue {
  Desc desc[kQueueSize];
  Avail avail;
  uint8_t pad[2];
  Used used;
};
static_assert(offsetof(Queue, avail) % 8 == 0);
static_assert(offsetof(Queue, used) % 8 == 0);
static_assert(sizeof(Queue) <= kPage);

struct NetHdr {
  uint8_t flags;
  uint8_t gso_type;
  uint16_t hdr_len;
  uint16_t gso_size;
  uint16_t csum_start;
  uint16_t csum_offset;
  uint16_t num_buffers;
};
static_assert(sizeof(NetHdr) == 12);

class Driver {
 public:
  bool init(Endpoint& ep) {
    fd_ = ep.fd();
    if (!find_device()) {
      std::fprintf(stderr, "virtionetd: no virtio-net device\n");
      return false;
    }
    if (!negotiate()) {
      std::fprintf(stderr, "virtionetd: feature negotiation failed\n");
      return false;
    }
    uint32_t rx_handle, tx_handle;
    if (!dma_alloc(fd_, kPage, &rxq_handle_, &rxq_void_) ||
        !dma_alloc(fd_, kPage, &txq_handle_, &txq_void_) ||
        !dma_alloc(fd_, kRxRing * DAVEOS_NIC_SLOT_SIZE, &rx_handle, &rx_pool_) ||
        !dma_alloc(fd_, kTxRing * DAVEOS_NIC_SLOT_SIZE, &tx_handle, &tx_pool_)) {
      std::fprintf(stderr, "virtionetd: queue alloc failed\n");
      return false;
    }
    rxq_ = static_cast<Queue*>(rxq_void_);
    txq_ = static_cast<Queue*>(txq_void_);
    std::memset(rxq_, 0, kPage);
    std::memset(txq_, 0, kPage);
    if (!setup_queue(0, rxq_handle_, rxq_) || !setup_queue(1, txq_handle_, txq_)) {
      std::fprintf(stderr, "virtionetd: queue setup failed\n");
      return false;
    }
    for (uint16_t i = 0; i < kTxRing; ++i) {
      if (!dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_DMA, tx_handle,
                    i * DAVEOS_NIC_SLOT_SIZE, DAVEOS_NIC_ADDR_DST_DMA,
                    txq_handle_, static_cast<uint32_t>(i * sizeof(Desc)))) {
        std::fprintf(stderr, "virtionetd: TX descriptor setup failed\n");
        return false;
      }
    }
    for (uint16_t i = 0; i < kRxRing; i++) {
      if (!dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_DMA, rx_handle,
                    i * DAVEOS_NIC_SLOT_SIZE, DAVEOS_NIC_ADDR_DST_DMA,
                    rxq_handle_, static_cast<uint32_t>(i * sizeof(Desc)))) {
        std::fprintf(stderr, "virtionetd: initial RX post failed\n");
        return false;
      }
      arm_rx(i);
    }
    wr(kRegStatus, rd(kRegStatus) | kStatusDriverOk);
    notify(0);
    if (!irq_attach(fd_, slot_, &irq_fd_)) {
      std::fprintf(stderr, "virtionetd: IRQ attach failed\n");
      return false;
    }
    char name[16];
    std::snprintf(name, sizeof(name), "virtio-net%u", ep.instance());
    if (!announce(fd_, DAVEOS_NIC_KIND_VIRTIO, name, mac_)) {
      std::fprintf(stderr, "virtionetd: announce failed\n");
      return false;
    }
    std::fprintf(stderr, "virtionetd: %s slot %u up\n", name, slot_);
    peer_.refresh(fd_);
    daveos::service::notify_ready();
    return true;
  }

  /* One poll iteration. Stop on revocation or a permanent poll failure. */
  bool step() {
    pollfd fds[3] = {{irq_fd_, POLLIN, 0},
                     {tx_in_flight_ < kTxRing ? peer_.trigger() : -1, POLLIN, 0},
                     {fd_, 0, 0}};
    const int n = poll(fds, 3, 50);
    if (n < 0) return errno == EINTR;
    for (const auto& fd : fds)
      if (fd.revents & (POLLHUP | POLLERR | POLLNVAL)) return false;
    if ((fds[0].revents & POLLIN) != 0) {
      uint64_t count = 0;
      (void)!read(irq_fd_, &count, sizeof(count));
      const uint32_t isr = rd(kRegIrqStatus);
      if (isr != 0) {
        wr(kRegIrqAck, isr);
      }
      (void)irq_ack(fd_, slot_);
    }
    peer_.refresh(fd_);
    drain_rx_used();
    drain_tx_used();
    if (tx_in_flight_ < kTxRing) {
      handle_tx();
    }
    return true;
  }

 private:
  uint32_t rd(uint32_t off) {
    uint32_t v = 0;
    (void)rd32(fd_, slot_, off, &v);
    return v;
  }
  void wr(uint32_t off, uint32_t v) { (void)wr32(fd_, slot_, off, v); }
  void notify(uint16_t q) {
    wr(kRegQueueSel, q);
    wr(kRegQueueNotify, q);
  }

  bool find_device() {
    for (uint32_t slot = 0; slot < 32; slot++) {
      uint32_t magic = 0, version = 0, dev = 0;
      if (!rd32(fd_, slot, kRegMagic, &magic) || magic != kMagic) {
        continue;
      }
      if (!rd32(fd_, slot, kRegVersion, &version) || version != kVersionModern) {
        continue;
      }
      if (!rd32(fd_, slot, kRegDeviceId, &dev) || dev != kDevNet) {
        continue;
      }
      slot_ = slot;
      return true;
    }
    return false;
  }

  bool negotiate() {
    wr(kRegStatus, 0);
    wr(kRegStatus, kStatusAck);
    wr(kRegStatus, kStatusAck | kStatusDriver);
    wr(kRegDevFeaturesSel, 0);
    const uint32_t f0 = rd(kRegDevFeatures);
    if ((f0 & kFeatMrgRxbuf) == 0) {
      wr(kRegStatus, kStatusFailed);
      return false; /* RX expects the 12-byte MRG header */
    }
    uint32_t want = kFeatMrgRxbuf;
    if ((f0 & kFeatMac) != 0) {
      want |= kFeatMac;
    }
    wr(kRegDrvFeaturesSel, 0);
    wr(kRegDrvFeatures, want);
    wr(kRegDrvFeaturesSel, 1);
    wr(kRegDrvFeatures, 1); /* VERSION_1 */
    wr(kRegStatus, rd(kRegStatus) | kStatusFeaturesOk);
    if ((rd(kRegStatus) & kStatusFeaturesOk) == 0) {
      wr(kRegStatus, kStatusFailed);
      return false;
    }
    const uint32_t w0 = rd(kRegConfig), w1 = rd(kRegConfig + 4);
    mac_[0] = static_cast<uint8_t>(w0);
    mac_[1] = static_cast<uint8_t>(w0 >> 8);
    mac_[2] = static_cast<uint8_t>(w0 >> 16);
    mac_[3] = static_cast<uint8_t>(w0 >> 24);
    mac_[4] = static_cast<uint8_t>(w1);
    mac_[5] = static_cast<uint8_t>(w1 >> 8);
    return true;
  }

  bool queue_pa(uint32_t grant_off, uint32_t handle, uint32_t page_off) {
    return dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_DMA, handle, page_off,
                    DAVEOS_NIC_ADDR_DST_MMIO, slot_, grant_off, 0) &&
           dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_DMA, handle, page_off,
                    DAVEOS_NIC_ADDR_DST_MMIO, slot_, grant_off + 4, 32);
  }

  bool setup_queue(uint16_t qidx, uint32_t handle, Queue* q) {
    wr(kRegQueueSel, qidx);
    if (rd(kRegQueueNumMax) < kQueueSize) {
      return false;
    }
    wr(kRegQueueNum, kQueueSize);
    (void)q;
    return queue_pa(kRegQueueDescLo, handle, 0) &&
           queue_pa(kRegQueueDrvLo, handle,
                    static_cast<uint32_t>(offsetof(Queue, avail))) &&
           queue_pa(kRegQueueDevLo, handle,
                    static_cast<uint32_t>(offsetof(Queue, used))) &&
           (wr(kRegQueueReady, 1), true);
  }

  uint8_t* rx_buffer(uint32_t idx) {
    return static_cast<uint8_t*>(rx_pool_) + idx * DAVEOS_NIC_SLOT_SIZE;
  }

  void arm_rx(uint16_t idx) {
    dma_sync_for_device(rx_buffer(idx), DAVEOS_NIC_SLOT_SIZE);
    Desc& d = rxq_->desc[idx];
    d.len = DAVEOS_NIC_SLOT_SIZE;
    d.flags = kDescWrite;
    d.next = 0;
    rxq_->avail.ring[rx_avail_ % kQueueSize] = idx;
    dma_barrier();
    rx_avail_ = static_cast<uint16_t>(rx_avail_ + 1);
    rxq_->avail.idx = rx_avail_;
    dma_barrier();
  }

  void drain_rx_used() {
    bool reposted = false;
    // Bound work even if the device immediately consumes reposted buffers.
    const uint16_t end = rxq_->used.idx;
    while (rx_last_used_ != end) {
      dma_barrier();
      const uint16_t u = rx_last_used_ % kQueueSize;
      const uint32_t id = rxq_->used.ring[u].id;
      const uint32_t len = rxq_->used.ring[u].len;
      rx_last_used_ = static_cast<uint16_t>(rx_last_used_ + 1);
      if (id >= kRxRing) continue;
      if (rx_continuations_) {
        --rx_continuations_;
      } else if (len >= sizeof(NetHdr) && len <= DAVEOS_NIC_SLOT_SIZE) {
        auto* buf = rx_buffer(id);
        dma_sync_for_cpu(buf, len);
        const uint16_t buffers = reinterpret_cast<const NetHdr*>(buf)->num_buffers;
        if (buffers == 1) {
          peer_.send(buf + sizeof(NetHdr), len - sizeof(NetHdr));
        } else if (buffers > 1 && buffers <= kRxRing) {
          // Oversize MRG_RXBUF packet: its continuations have no NetHdr.
          rx_continuations_ = static_cast<uint16_t>(buffers - 1);
        }
      }
      arm_rx(static_cast<uint16_t>(id));
      reposted = true;
    }
    if (reposted) {
      notify(0);
    }
  }

  void handle_tx() {
    bool posted = false;
    // Used descriptors need not arrive in the order they were submitted.
    for (uint16_t idx = 0; idx < kTxRing; ++idx) {
      if (tx_busy_[idx]) continue;
      auto* buf = static_cast<uint8_t*>(tx_pool_) + idx * DAVEOS_NIC_SLOT_SIZE;
      auto* frame = buf + sizeof(NetHdr);
      size_t frame_len;
      if (!peer_.receive(frame, DAVEOS_NIC_SLOT_SIZE - sizeof(NetHdr), frame_len))
        break;
      const size_t wire_len = frame_len < kMinWire ? kMinWire : frame_len;
      std::memset(buf, 0, sizeof(NetHdr));
      auto* hdr = reinterpret_cast<NetHdr*>(buf);
      hdr->num_buffers = 1;
      if (wire_len > frame_len) {
        std::memset(frame + frame_len, 0, wire_len - frame_len);
      }
      dma_sync_for_device(buf, sizeof(NetHdr) + wire_len);

      Desc& d = txq_->desc[idx];
      d.len = static_cast<uint32_t>(sizeof(NetHdr) + wire_len);
      d.flags = 0;
      d.next = 0;
      txq_->avail.ring[tx_avail_ % kQueueSize] = idx;
      dma_barrier();
      tx_avail_ = static_cast<uint16_t>(tx_avail_ + 1);
      txq_->avail.idx = tx_avail_;
      dma_barrier();
      tx_busy_[idx] = true;
      tx_in_flight_++;
      posted = true;
    }
    if (posted) {
      notify(1);
    }
  }

  void drain_tx_used() {
    while (tx_last_used_ != txq_->used.idx) {
      dma_barrier();
      const uint16_t u = tx_last_used_ % kQueueSize;
      const uint32_t id = txq_->used.ring[u].id;
      tx_last_used_ = static_cast<uint16_t>(tx_last_used_ + 1);
      if (id < kTxRing && tx_busy_[id]) {
        tx_busy_[id] = false;
        tx_in_flight_--;
      }
    }
  }

  netd::NetPeer peer_;
  int fd_ = -1;
  int irq_fd_ = -1;
  uint32_t slot_ = 0;
  uint8_t mac_[6]{};
  uint32_t rxq_handle_ = 0, txq_handle_ = 0;
  void* rxq_void_ = nullptr;
  void* txq_void_ = nullptr;
  Queue* rxq_ = nullptr;
  Queue* txq_ = nullptr;
  void* rx_pool_ = nullptr;
  void* tx_pool_ = nullptr;
  uint16_t rx_avail_ = 0, rx_last_used_ = 0;
  uint16_t rx_continuations_ = 0;
  uint16_t tx_avail_ = 0, tx_last_used_ = 0;
  uint16_t tx_in_flight_ = 0;
  bool tx_busy_[kTxRing]{};
};

}  // namespace

int main() {
  Endpoint ep(kEndpointFd);
  if (!ep.ok() || ep.is_pipe()) {
    std::fprintf(stderr, "virtionetd: no usable endpoint\n");
    return 1;
  }
  Driver drv;
  if (!drv.init(ep)) {
    return 1;
  }
  while (drv.step()) {
  }
  return 0;
}
