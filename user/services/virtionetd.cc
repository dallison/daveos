/*
 * Userspace virtio-net driver (Phase D2) for QEMU virt. Runs under drvd
 * as the "netnic" service: mediated MMIO for the virtio-mmio registers,
 * DMA_ALLOC pages for the queue rings, and leased Subspace RX slots as
 * the frame buffers the device DMAs into directly. TX frames arrive on
 * the tx_frames channel already sitting in their slots; the driver
 * points a TX descriptor at the slot (12-byte virtio header at +4, so
 * the frame lands at DAVEOS_NIC_TX_HEADROOM) and releases the message
 * when the device completes it. One TX frame is outstanding at a time:
 * the Subspace subscriber holds a single message.
 */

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
constexpr uint16_t kRxRing = 16; /* leases outstanding on the RX channel */
constexpr uint16_t kTxRing = 16; /* TX frames in flight simultaneously */
constexpr size_t kPage = 4096;
constexpr size_t kMinWire = 60;
static_assert(kRxRing <= Endpoint::kNicRxLeases);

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
    ep_ = &ep;
    fd_ = ep.fd();
    tx_sub_ = &ep.tx_subscriber();
    rx_pub_ = &ep.rx_publisher();
    if (!find_device()) {
      std::fprintf(stderr, "virtionetd: no virtio-net device\n");
      return false;
    }
    if (!negotiate()) {
      std::fprintf(stderr, "virtionetd: feature negotiation failed\n");
      return false;
    }
    if (!dma_alloc(fd_, kPage, &rxq_handle_, &rxq_void_) ||
        !dma_alloc(fd_, kPage, &txq_handle_, &txq_void_)) {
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
    wr(kRegStatus, rd(kRegStatus) | kStatusDriverOk);
    for (uint16_t i = 0; i < kRxRing; i++) {
      if (!post_rx(i)) {
        std::fprintf(stderr, "virtionetd: initial RX post failed\n");
        return false;
      }
      arm_rx(i);
    }
    notify(0);
    if (!irq_attach(fd_, slot_, &irq_fd_)) {
      std::fprintf(stderr, "virtionetd: IRQ attach failed\n");
      return false;
    }
    if (!announce(fd_, DAVEOS_NIC_KIND_VIRTIO, "virtio-net0", mac_)) {
      std::fprintf(stderr, "virtionetd: announce failed\n");
      return false;
    }
    std::fprintf(stderr, "virtionetd: virtio-net0 slot %u up\n", slot_);
    daveos::service::notify_ready();
    return true;
  }

  /* One poll iteration. False when the endpoint is revoked. */
  bool step() {
    pollfd fds[3] = {{irq_fd_, POLLIN, 0},
                     {tx_sub_->poll_fd, POLLIN, 0},
                     {fd_, 0, 0}};
    const int n = poll(fds, 3, 100);
    if (n < 0) {
      return true; /* EINTR etc: retry */
    }
    if ((fds[2].revents & POLLHUP) != 0) {
      return false;
    }
    if ((fds[0].revents & POLLIN) != 0) {
      uint64_t count = 0;
      (void)!read(irq_fd_, &count, sizeof(count));
      const uint32_t isr = rd(kRegIrqStatus);
      if (isr != 0) {
        wr(kRegIrqAck, isr);
      }
      (void)irq_ack(fd_, slot_);
    }
    /* Every pass: with no buffer posted there is no interrupt to retry on. */
    drain_rx_used();
    drain_tx_used();
    if ((fds[1].revents & POLLIN) != 0) {
      /* Drain the trigger counter so poll sleeps; queued messages are
       * picked up by the unconditional attempt below, because the
       * counter may reach zero while one is still held here. */
      uint64_t count = 0;
      (void)!read(tx_sub_->poll_fd, &count, sizeof(count));
    }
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
      return false; /* kernel RX strip assumes the 12-byte MRG header */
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

  bool post_rx(uint16_t idx) {
    SubspacePublisherBufferLease lease = subspace_acquire_publisher_buffer(rx_pub_);
    if (lease.buffer == nullptr) {
      return false;
    }
    dma_sync_for_device(lease.buffer, DAVEOS_NIC_SLOT_SIZE);
    if (!dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_RX_SLOT,
                  static_cast<uint32_t>(lease.slot_id), 0,
                  DAVEOS_NIC_ADDR_DST_DMA, rxq_handle_,
                  static_cast<uint32_t>(idx * sizeof(Desc)))) {
      (void)subspace_release_publisher_buffer(rx_pub_, lease);
      return false;
    }
    leases_[idx] = lease;
    return true;
  }

  void arm_rx(uint16_t idx) {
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
    bool published = false;
    /* Retry any slot whose replacement lease was unavailable last time. */
    for (uint16_t i = 0; i < kRxRing; i++) {
      if (leases_[i].buffer == nullptr && post_rx(i)) {
        arm_rx(i);
        reposted = true;
      }
    }
    while (rx_last_used_ != rxq_->used.idx) {
      dma_barrier();
      const uint16_t u = rx_last_used_ % kQueueSize;
      const uint32_t id = rxq_->used.ring[u].id;
      uint32_t len = rxq_->used.ring[u].len;
      rx_last_used_ = static_cast<uint16_t>(rx_last_used_ + 1);
      if (id >= kRxRing || leases_[id].buffer == nullptr) {
        continue;
      }
      if (len == 0 || len > DAVEOS_NIC_SLOT_SIZE) {
        len = DAVEOS_NIC_SLOT_SIZE;
      }
      dma_sync_for_cpu(leases_[id].buffer, len);
      if (subspace_publish_publisher_buffer(rx_pub_, leases_[id], len) != 0) {
        published = true;
      } else {
        std::fprintf(stderr, "virtionetd: RX publish failed\n");
      }
      leases_[id].buffer = nullptr;
      if (post_rx(static_cast<uint16_t>(id))) {
        arm_rx(static_cast<uint16_t>(id));
        reposted = true;
      }
    }
    if (published) {
      (void)ep_->ring_doorbell();
    }
    if (reposted) {
      notify(0);
    }
  }

  void handle_tx() {
    bool posted = false;
    while (tx_in_flight_ < kTxRing) {
      SubspaceMessage msg{};
      if (!subspace_read_message_keep(tx_sub_, &msg, /*wait=*/false)) {
        break;
      }
      auto drop = [&] {
        (void)subspace_release_message(tx_sub_, &msg);
      };
      if (msg.length <= DAVEOS_NIC_TX_HEADROOM ||
          msg.length > DAVEOS_NIC_SLOT_SIZE) {
        drop();
        continue;
      }
      const size_t frame_len = msg.length - DAVEOS_NIC_TX_HEADROOM;
      size_t wire_len = frame_len < kMinWire ? kMinWire : frame_len;
      auto* buf = static_cast<uint8_t*>(msg.buffer);
      /* Header at +4 puts the frame exactly at the headroom offset. */
      std::memset(buf + 4, 0, sizeof(NetHdr));
      auto* hdr = reinterpret_cast<NetHdr*>(buf + 4);
      hdr->num_buffers = 1;
      if (wire_len > frame_len) {
        std::memset(buf + DAVEOS_NIC_TX_HEADROOM + frame_len, 0,
                    wire_len - frame_len);
      }
      dma_sync_for_device(buf, DAVEOS_NIC_TX_HEADROOM + wire_len);

      const uint16_t idx = static_cast<uint16_t>(tx_avail_ % kQueueSize);
      Desc& d = txq_->desc[idx];
      d.len = static_cast<uint32_t>(sizeof(NetHdr) + wire_len);
      d.flags = 0;
      d.next = 0;
      if (!dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_TX_SLOT,
                    static_cast<uint32_t>(msg.slot_id), 4,
                    DAVEOS_NIC_ADDR_DST_DMA, txq_handle_,
                    static_cast<uint32_t>(idx * sizeof(Desc)))) {
        drop();
        continue;
      }
      txq_->avail.ring[idx] = idx;
      dma_barrier();
      tx_avail_ = static_cast<uint16_t>(tx_avail_ + 1);
      txq_->avail.idx = tx_avail_;
      dma_barrier();
      tx_held_msgs_[idx] = msg;
      tx_held_valid_[idx] = true;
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
      if (id < kQueueSize && tx_held_valid_[id]) {
        (void)subspace_release_message(tx_sub_, &tx_held_msgs_[id]);
        tx_held_valid_[id] = false;
        tx_in_flight_--;
      }
    }
  }

  Endpoint* ep_ = nullptr;
  SubspaceSubscriber* tx_sub_ = nullptr;
  SubspacePublisher* rx_pub_ = nullptr;
  int fd_ = -1;
  int irq_fd_ = -1;
  uint32_t slot_ = 0;
  uint8_t mac_[6]{};
  uint32_t rxq_handle_ = 0, txq_handle_ = 0;
  void* rxq_void_ = nullptr;
  void* txq_void_ = nullptr;
  Queue* rxq_ = nullptr;
  Queue* txq_ = nullptr;
  SubspacePublisherBufferLease leases_[kRxRing]{};
  uint16_t rx_avail_ = 0, rx_last_used_ = 0;
  uint16_t tx_avail_ = 0, tx_last_used_ = 0;
  uint16_t tx_in_flight_ = 0;
  bool tx_held_valid_[kQueueSize]{};
  SubspaceMessage tx_held_msgs_[kQueueSize]{};
};

}  // namespace

int main() {
  Endpoint ep(kEndpointFd);
  if (!ep.ok() || !ep.has_nic()) {
    std::fprintf(stderr, "virtionetd: no usable endpoint\n");
    return 1;
  }
  Driver drv;
  if (!drv.init(ep)) {
    return 1;
  }
  while (drv.step()) {
  }
  /* Revoked: the kernel has already reset the device. */
  return 0;
}
