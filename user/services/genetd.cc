/*
 * Userspace BCM2711 GENET v5 driver (Phase D2) for Raspberry Pi 4.
 *
 * Port of kernel/dev/genet.cc behind mediated MMIO and kernel-written
 * descriptor addresses (DAVEOS_SERVICE_IOC_NIC_DMA_ADDR). Uses a 16-slot
 * ring so every RX descriptor points directly at a leased Subspace RX
 * slot, and TX descriptors point directly at the held tx_frames slot at
 * offset DAVEOS_NIC_TX_HEADROOM. Boot with `daveos.netnic` so the
 * builtin kernel GENET driver leaves the controller untouched.
 */

#include "nic_hw.h"
#include "service.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <time.h>
#include <unistd.h>

namespace {

using namespace daveos::service;
using namespace daveos::service::nic;

constexpr uint32_t kPort = 0x04, kRxFlush = 0x08, kRgmii = 0x8c;
constexpr uint32_t kIrqClear = 0x208, kMask = 0x210, kUnmask = 0x214;
constexpr uint32_t kRxDone = 1u << 13, kTxDone = 1u << 16;
constexpr uint32_t kRxControl = 0x300, kBufferSize = 0x3b4;
constexpr uint32_t kCommand = 0x808, kMac0 = 0x80c, kMac1 = 0x810;
constexpr uint32_t kMaxFrame = 0x814, kTxFlush = 0xb34, kMdio = 0xe14;
constexpr uint32_t kRxDesc = 0x2000, kTxDesc = 0x4000;
constexpr uint32_t kRxRing = 0x3000, kTxRing = 0x5000;
constexpr uint32_t kHwIndex = 8, kSwIndex = 12, kDmaControl = 0x44;
constexpr uint32_t kSlots = 16, kBuffer = DAVEOS_NIC_SLOT_SIZE, kDescBytes = 12;
constexpr uint32_t kWholeFrame = (1u << 13) | (1u << 14);
constexpr uint32_t kDmaEnable = (1u << 17) | 1u;
constexpr uint32_t kRxPad = 2;
constexpr uint32_t kPhyAddr = 1;
constexpr uint32_t kMinWire = 60;
static_assert(kSlots <= Endpoint::kNicRxLeases);

uint64_t monotonic_ns() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
         static_cast<uint64_t>(ts.tv_nsec);
}

void delay_us(uint32_t us) {
  const uint64_t end = monotonic_ns() + static_cast<uint64_t>(us) * 1000ull;
  while (monotonic_ns() < end) {
  }
}

class Driver {
 public:
  bool init(Endpoint& ep) {
    ep_ = &ep;
    fd_ = ep.fd();
    tx_sub_ = &ep.tx_subscriber();
    rx_pub_ = &ep.rx_publisher();

    uint32_t rev = 0;
    if (!rd32(fd_, 0, 0, &rev) || ((rev >> 24) & 15u) != 6u) {
      std::fprintf(stderr, "genetd: unsupported revision %08x\n", rev);
      return false;
    }

    const uint32_t hi = rd(kMac0), lo = rd(kMac1) & 0xffffu;
    if ((hi | lo) == 0 || (hi & (1u << 24)) != 0) {
      std::fprintf(stderr, "genetd: no firmware MAC in controller\n");
      return false;
    }
    for (unsigned i = 0; i < 4; ++i) {
      mac_[i] = static_cast<uint8_t>(hi >> (24 - 8 * i));
    }
    mac_[4] = static_cast<uint8_t>(lo >> 8);
    mac_[5] = static_cast<uint8_t>(lo);

    reset_mac();
    if (!setup_phy()) {
      std::fprintf(stderr, "genetd: MDIO setup failed\n");
      return false;
    }

    wr(kMac0, (uint32_t(mac_[0]) << 24) | (uint32_t(mac_[1]) << 16) |
                  (uint32_t(mac_[2]) << 8) | mac_[3]);
    wr(kMac1, (uint32_t(mac_[4]) << 8) | mac_[5]);
    rx_ = setup_ring(kRxRing);
    tx_ = setup_ring(kTxRing);
    tx_hw_ = tx_;

    for (uint32_t i = 0; i < kSlots; ++i) {
      if (!post_rx(i)) {
        std::fprintf(stderr, "genetd: initial RX lease %u failed\n", i);
        return false;
      }
    }

    if (!irq_attach(fd_, 0, &irq_fd_)) {
      std::fprintf(stderr, "genetd: IRQ attach failed\n");
      return false;
    }

    dma_barrier();
    wr(kIrqClear, ~0u);
    wr(kTxRing + kDmaControl, kDmaEnable);
    wr(kRxRing + kDmaControl, kDmaEnable);
    wr(kUnmask, kRxDone | kTxDone);

    if (!announce(fd_, DAVEOS_NIC_KIND_GENET, "eth0", mac_)) {
      std::fprintf(stderr, "genetd: announce failed\n");
      return false;
    }
    std::fprintf(stderr, "genetd: eth0 %02x:%02x:%02x:%02x:%02x:%02x up\n",
                 mac_[0], mac_[1], mac_[2], mac_[3], mac_[4], mac_[5]);
    daveos::service::notify_ready();
    update_link();
    next_link_ns_ = monotonic_ns() + 500000000ull;
    return true;
  }

  bool step() {
    pollfd fds[3] = {{irq_fd_, POLLIN, 0},
                     {tx_sub_->poll_fd, POLLIN, 0},
                     {fd_, 0, 0}};
    const int n = poll(fds, 3, 50);
    if (n < 0) {
      return true;
    }
    if ((fds[2].revents & POLLHUP) != 0) {
      return false;
    }
    if ((fds[0].revents & POLLIN) != 0) {
      uint64_t count = 0;
      (void)!read(irq_fd_, &count, sizeof(count));
      wr(kIrqClear, kRxDone | kTxDone);
      (void)irq_ack(fd_, 0);
      receive();
    }
    drain_tx();
    if ((fds[1].revents & POLLIN) != 0) {
      uint64_t count = 0;
      (void)!read(tx_sub_->poll_fd, &count, sizeof(count));
    }
    if (static_cast<uint16_t>(tx_ - tx_hw_) < kSlots) {
      handle_tx();
    }
    const uint64_t now = monotonic_ns();
    if (now >= next_link_ns_) {
      next_link_ns_ = now + 500000000ull;
      update_link();
      receive();
    }
    return true;
  }

 private:
  uint32_t rd(uint32_t off) {
    uint32_t v = 0;
    (void)rd32(fd_, 0, off, &v);
    return v;
  }
  void wr(uint32_t off, uint32_t v) { (void)wr32(fd_, 0, off, v); }

  int mdio(uint32_t reg, int value = -1) {
    constexpr uint32_t kBusy = 1u << 29;
    if ((rd(kMdio) & kBusy) != 0) {
      return -1;
    }
    uint32_t cmd = (kPhyAddr << 21) | (reg << 16);
    cmd |= value < 0 ? (2u << 26)
                     : (1u << 26) | (static_cast<uint32_t>(value) & 0xffffu);
    wr(kMdio, cmd);
    wr(kMdio, cmd | kBusy);
    const uint64_t end = monotonic_ns() + 500000ull;
    do {
      const uint32_t res = rd(kMdio);
      if ((res & kBusy) == 0) {
        return (res & (1u << 28)) != 0 ? -1 : static_cast<int>(res & 0xffffu);
      }
    } while (monotonic_ns() < end);
    return -1;
  }

  bool setup_phy() {
    const int id = mdio(2), model = mdio(3);
    if (id <= 0 || id == 0xffff || model < 0) {
      return false;
    }
    if (mdio(0x18, 0x7007) < 0) {
      return false;
    }
    const int aux = mdio(0x18);
    if (aux < 0 || mdio(0x18, aux | 0x8107) < 0 || mdio(0x1c, 3 << 10) < 0) {
      return false;
    }
    const int clock = mdio(0x1c);
    if (clock < 0 ||
        mdio(0x1c, 0x8000 | (3 << 10) | (clock & 0x1ff)) < 0) {
      return false;
    }
    return mdio(4, 0x01e1) >= 0 && mdio(9, 0x0200) >= 0 &&
           mdio(0, 0x1200) >= 0;
  }

  void reset_mac() {
    wr(kMask, ~0u);
    wr(kMask + 0x40, ~0u);
    wr(kCommand, 0);
    wr(kTxRing + kDmaControl, 0);
    wr(kRxRing + kDmaControl, 0);
    wr(kPort, 3);
    wr(kRxFlush, 2);
    delay_us(10);
    wr(kRxFlush, 0);
    delay_us(10);
    wr(kCommand, (1u << 13) | (1u << 15));
    delay_us(2);
    wr(kCommand, 0);
    wr(kTxFlush, 1);
    delay_us(10);
    wr(kTxFlush, 0);
    wr(kMaxFrame, 1536);
    wr(kRxControl, 2);
    wr(kBufferSize, 1);
    wr(kRxControl + 8, 0x80);
    wr(0x610, 0xf0);
  }

  uint16_t setup_ring(uint32_t ring) {
    wr(ring + 0x4c, 8);
    wr(ring + 0x14, 0);
    wr(ring + 0x1c, kSlots * kDescBytes / 4 - 1);
    wr(ring + 0x00, 0);
    wr(ring + 0x2c, 0);
    const uint16_t index = static_cast<uint16_t>(rd(ring + kHwIndex) & 0xffffu);
    wr(ring + kSwIndex, index);
    wr(ring + 0x10, (kSlots << 16) | kBuffer);
    wr(ring + 0x24, 1);
    wr(ring + 0x28, ring == kRxRing ? (5u << 16) | 16u : 0);
    wr(ring + 0x40, 1u << 16);
    return index;
  }

  bool post_rx(uint32_t slot) {
    SubspacePublisherBufferLease lease =
        subspace_acquire_publisher_buffer(rx_pub_);
    if (lease.buffer == nullptr) {
      return false;
    }
    dma_sync_for_device(lease.buffer, kBuffer);
    const uint32_t desc = kRxDesc + slot * kDescBytes;
    if (!dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_RX_SLOT,
                  static_cast<uint32_t>(lease.slot_id), 0,
                  DAVEOS_NIC_ADDR_DST_MMIO, 0, desc + 4, 0) ||
        !dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_RX_SLOT,
                  static_cast<uint32_t>(lease.slot_id), 0,
                  DAVEOS_NIC_ADDR_DST_MMIO, 0, desc + 8, 32)) {
      (void)subspace_release_publisher_buffer(rx_pub_, lease);
      return false;
    }
    wr(desc, (kBuffer << 16) | 0x8000u);
    leases_[slot] = lease;
    return true;
  }

  void update_link() {
    if (mdio(1) < 0) {
      return;
    }
    const int status = mdio(1);
    if (status < 0 || status == 0xffff) {
      return;
    }
    const int aux = (status & 0x24) == 0x24 ? mdio(0x19) : 0;
    if (aux < 0 || aux == 0xffff) {
      return;
    }
    const uint32_t mode = static_cast<uint32_t>((aux >> 8) & 7);
    if (mode == mode_ || mode == 4) {
      return;
    }
    mode_ = mode;
    wr(kCommand, 0);
    const uint32_t rgmii = (rd(kRgmii) & ~0x30u) | (1u << 16) | (1u << 6);
    wr(kRgmii, rgmii | (mode != 0 ? 0x10u : 0));
    if (mode == 0) {
      std::fprintf(stderr, "genetd: eth0 link down\n");
      return;
    }
    const uint32_t speed = mode >= 6 ? 2 : mode >= 3 ? 1 : 0;
    const bool full = mode == 7 || mode == 5 || mode == 2;
    wr(kCommand, (speed << 2) | (full ? 0 : 1u << 10) | 3u);
    std::fprintf(stderr, "genetd: eth0 link up %u Mbps %s duplex\n",
                 speed == 2 ? 1000u : speed == 1 ? 100u : 10u,
                 full ? "full" : "half");
  }

  void receive() {
    bool published = false;
    const uint16_t producer =
        static_cast<uint16_t>(rd(kRxRing + kHwIndex) & 0xffffu);
    for (uint32_t n = 0; rx_ != producer && n < kSlots; ++n) {
      const uint32_t slot = rx_ % kSlots;
      if (leases_[slot].buffer == nullptr) {
        /* Published on an earlier pass that found no replacement. The
         * hardware gets the descriptor back only with a buffer we own. */
        if (!post_rx(slot)) {
          break;
        }
        dma_barrier();
        wr(kRxRing + kSwIndex, ++rx_);
        continue;
      }
      const uint32_t status = rd(kRxDesc + slot * kDescBytes);
      const uint32_t len = (status >> 16) & 0xfffu;
      constexpr uint32_t kRxFatal = 0xfu;
      if ((status & (kWholeFrame | kRxFatal)) == kWholeFrame &&
          len >= 14 + kRxPad && len <= kBuffer) {
        dma_barrier();
        dma_sync_for_cpu(leases_[slot].buffer, len);
        if (subspace_publish_publisher_buffer(rx_pub_, leases_[slot], len) !=
            0) {
          published = true;
        }
        leases_[slot].buffer = nullptr;
        if (!post_rx(slot)) {
          /* Stop advancing sw_index until a replacement lease is free. */
          break;
        }
      }
      dma_barrier();
      wr(kRxRing + kSwIndex, ++rx_);
    }
    if (published) {
      (void)ep_->ring_doorbell();
    }
  }

  void drain_tx() {
    if (tx_hw_ == tx_) {
      return;
    }
    const uint16_t hw = static_cast<uint16_t>(rd(kTxRing + kHwIndex) & 0xffffu);
    while (tx_hw_ != hw && tx_hw_ != tx_) {
      const uint32_t slot = tx_hw_ % kSlots;
      if (tx_held_valid_[slot]) {
        (void)subspace_release_message(tx_sub_, &tx_held_msgs_[slot]);
        tx_held_valid_[slot] = false;
      }
      ++tx_hw_;
    }
  }

  void handle_tx() {
    if (mode_ == 0) {
      return;
    }
    while (static_cast<uint16_t>(tx_ - tx_hw_) < kSlots) {
      SubspaceMessage msg{};
      if (!subspace_read_message_keep(tx_sub_, &msg, /*wait=*/false)) {
        break;
      }
      auto drop = [&] { (void)subspace_release_message(tx_sub_, &msg); };
      if (msg.length <= DAVEOS_NIC_TX_HEADROOM ||
          msg.length > DAVEOS_NIC_SLOT_SIZE) {
        drop();
        continue;
      }
      const size_t frame_len = msg.length - DAVEOS_NIC_TX_HEADROOM;
      const size_t wire_len = frame_len < kMinWire ? kMinWire : frame_len;
      auto* buf = static_cast<uint8_t*>(msg.buffer) + DAVEOS_NIC_TX_HEADROOM;
      if (wire_len > frame_len) {
        std::memset(buf + frame_len, 0, wire_len - frame_len);
      }
      dma_sync_for_device(buf, wire_len);

      const uint32_t slot = tx_ % kSlots;
      const uint32_t desc = kTxDesc + slot * kDescBytes;
      if (!dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_TX_SLOT,
                    static_cast<uint32_t>(msg.slot_id), DAVEOS_NIC_TX_HEADROOM,
                    DAVEOS_NIC_ADDR_DST_MMIO, 0, desc + 4, 0) ||
          !dma_addr(fd_, DAVEOS_NIC_ADDR_SRC_TX_SLOT,
                    static_cast<uint32_t>(msg.slot_id), DAVEOS_NIC_TX_HEADROOM,
                    DAVEOS_NIC_ADDR_DST_MMIO, 0, desc + 8, 32)) {
        drop();
        continue;
      }
      wr(desc, (static_cast<uint32_t>(wire_len) << 16) | kWholeFrame |
                   (0x3fu << 7) | 0x40u);
      dma_barrier();
      tx_held_msgs_[slot] = msg;
      tx_held_valid_[slot] = true;
      wr(kTxRing + kSwIndex, ++tx_);
    }
  }

  Endpoint* ep_ = nullptr;
  SubspaceSubscriber* tx_sub_ = nullptr;
  SubspacePublisher* rx_pub_ = nullptr;
  int fd_ = -1;
  int irq_fd_ = -1;
  uint8_t mac_[6]{};
  SubspacePublisherBufferLease leases_[kSlots]{};
  uint16_t rx_ = 0, tx_ = 0, tx_hw_ = 0;
  uint32_t mode_ = 0;
  uint64_t next_link_ns_ = 0;
  bool tx_held_valid_[kSlots]{};
  SubspaceMessage tx_held_msgs_[kSlots]{};
};

}  // namespace

int main() {
  Endpoint ep(kEndpointFd);
  if (!ep.ok() || !ep.has_nic()) {
    std::fprintf(stderr, "genetd: no usable endpoint\n");
    return 1;
  }
  Driver drv;
  if (!drv.init(ep)) {
    return 1;
  }
  while (drv.step()) {
  }
  /* Revoked: the kernel has already stopped DMA. */
  return 0;
}
