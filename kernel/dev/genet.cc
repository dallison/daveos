/* BCM2711 GENET v5, default RX/TX queues and the Pi 4B's BCM54xx PHY. */
#include "genet.h"

#include "board.h"
#include "safety.h"

#ifdef BOARD_GENET_BASE
#include "cmdline.h"
#include "cpu.h"
#include "intc.h"
#include "ipv4.h"
#include "irq_registry.h"
#include "irqsave.h"
#include "net.h"
#include "pmm.h"
#include "timer.h"

#include <new>
#include <stdio.h>
#include <string.h>

namespace {

constexpr unsigned kPort = 0x04, kRxFlush = 0x08, kRgmii = 0x8c;
constexpr unsigned kIrqClear = 0x208, kMask = 0x210, kUnmask = 0x214;
constexpr unsigned kRxDone = 1u << 13;
constexpr unsigned kRxControl = 0x300, kBufferSize = 0x3b4;
constexpr unsigned kCommand = 0x808, kMac0 = 0x80c, kMac1 = 0x810;
constexpr unsigned kMaxFrame = 0x814, kTxFlush = 0xb34, kMdio = 0xe14;
constexpr unsigned kRxDesc = 0x2000, kTxDesc = 0x4000;
constexpr unsigned kRxRing = 0x3000, kTxRing = 0x5000;
constexpr unsigned kHwIndex = 8, kSwIndex = 12, kDmaControl = 0x44;
constexpr unsigned kDmaStatus = 0x48, kDmaDisabled = 1;
constexpr unsigned kSlots = 256, kBuffer = 2048, kDescBytes = 12;
constexpr unsigned kWholeFrame = (1u << 13) | (1u << 14);  // SOP + EOP
constexpr unsigned kDmaEnable = (1u << 17) | 1u;  // ring 16 + engine
constexpr unsigned kRxPad = 2;
static_assert(PAGE_SIZE == 2 * kBuffer);

uint32_t read_reg(unsigned offset) {
  return *reinterpret_cast<volatile uint32_t*>(BOARD_GENET_BASE + offset);
}

void write_reg(unsigned offset, uint32_t value) {
  *reinterpret_cast<volatile uint32_t*>(BOARD_GENET_BASE + offset) = value;
}

void delay_us(unsigned us) {
  const uint64_t end = timer.monotonic_ns() + us * 1000ull;
  while (timer.monotonic_ns() < end) {}
}

/* Clause 22. Bound each transaction, including a missing PHY or clock.
 * Link negotiation itself takes seconds and is never waited on here. */
int mdio(unsigned reg, int value = -1) {
  constexpr unsigned busy = 1u << 29;
  if (read_reg(kMdio) & busy) {
    return -1;
  }
  unsigned cmd = (BOARD_GENET_PHY << 21) | (reg << 16);
  cmd |= value < 0 ? (2u << 26) : (1u << 26) | (value & 0xffff);
  write_reg(kMdio, cmd);
  write_reg(kMdio, cmd | busy);
  const uint64_t end = timer.monotonic_ns() + 500000;
  do {
    uint32_t result = read_reg(kMdio);
    if (!(result & busy)) {
      return result & (1u << 28) ? -1 : static_cast<int>(result & 0xffff);
    }
  } while (timer.monotonic_ns() < end);
  return -1;
}

bool setup_phy() {
  int id = mdio(2);
  int model = mdio(3);
  if (id <= 0 || id == 0xffff || model < 0) {
    return false;
  }
  printf("bcmgenet: PHY %04x:%04x\n", id, model);
  /* rgmii-rxid: AUX control shadow 7 supplies the RX clock delay;
   * clock control shadow 3 must not add a second TX delay. */
  if (mdio(0x18, 0x7007) < 0) {
    return false;
  }
  int aux = mdio(0x18);
  if (aux < 0 || mdio(0x18, aux | 0x8107) < 0 || mdio(0x1c, 3 << 10) < 0) {
    return false;
  }
  int clock = mdio(0x1c);
  if (clock < 0 || mdio(0x1c, 0x8000 | (3 << 10) | (clock & 0x1ff)) < 0) {
    return false;
  }
  /* Advertise 10/100 and 1000BASE-T full duplex, clear power-down and
   * isolation left by a bootloader, then start auto-negotiation. */
  return mdio(4, 0x01e1) >= 0 && mdio(9, 0x0200) >= 0 && mdio(0, 0x1200) >= 0;
}

void reset_mac() {
  write_reg(kMask, ~0u);
  write_reg(kMask + 0x40, ~0u);  // secondary interrupt bank
  write_reg(kCommand, 0);
  write_reg(kTxRing + kDmaControl, 0);
  write_reg(kRxRing + kDmaControl, 0);
  write_reg(kPort, 3);  // external gigabit PHY
  write_reg(kRxFlush, 2);
  delay_us(10);
  write_reg(kRxFlush, 0);
  delay_us(10);
  write_reg(kCommand, (1u << 13) | (1u << 15));  // reset with local RX clock
  delay_us(2);
  write_reg(kCommand, 0);
  write_reg(kTxFlush, 1);
  delay_us(10);
  write_reg(kTxFlush, 0);
  write_reg(kMaxFrame, 1536);
  write_reg(kRxControl, 2);  // two-byte prefix, no status block
  write_reg(kBufferSize, 1);
  /* One descriptor per frame. The threshold is in 16-byte units; a reset
   * value below a 1500-byte frame posts SOP without EOP, and receive()
   * then drops the descriptor. Hold TX until the DMA descriptor is done. */
  write_reg(kRxControl + 8, 0x80);  // RBUF_PKT_RDY_THLD, 2048 bytes
  write_reg(0x610, 0xf0);           // TBUF_PKT_RDY_THLD
}

/* Descriptors are MMIO SRAM. Pointers are word offsets; the hardware
 * index is a free-running 16-bit counter, not reset by a warm boot. */
uint16_t setup_ring(unsigned ring) {
  write_reg(ring + 0x4c, 8);  // SCB burst length
  write_reg(ring + 0x14, 0);
  write_reg(ring + 0x1c, kSlots * kDescBytes / 4 - 1);
  write_reg(ring + 0x00, 0);
  write_reg(ring + 0x2c, 0);
  uint16_t index = read_reg(ring + kHwIndex) & 0xffff;
  write_reg(ring + kSwIndex, index);
  write_reg(ring + 0x10, (kSlots << 16) | kBuffer);
  write_reg(ring + 0x24, 1);  // interrupt after one packet
  write_reg(ring + 0x28, ring == kRxRing ? (5u << 16) | 16u : 0);
  write_reg(ring + 0x40, 1u << 16);  // only the default ring
  return index;
}

/* Each slot owns whole Cortex-A72 cache lines. The SCB DMA address is the
 * ARM physical address, not the VideoCore bus alias used by other devices. */
void sync_buffer(uint8_t* buf, size_t len, bool receive) {
  for (size_t i = 0; i < len; i += 64) {
    uintptr_t va = reinterpret_cast<uintptr_t>(buf + i);
    if (receive) {
      cpu_dcache_invalidate_va(va);
    } else {
      cpu_dcache_clean_va(va);
    }
  }
  cpu_dma_barrier();
}

class Ethernet;
Ethernet* device;
uint64_t next_link_check;

class Ethernet final : public NetDevice {
 public:
  ~Ethernet() override {
    if (device == this) {
      IrqSave lock;
      device = nullptr;
      write_reg(kMask, ~0u);
      IrqRegistry::unregister_irq(BOARD_IRQ_GENET);
      if (!Genet::stop_dma()) {
        /* Never recycle pages while DMA may still own them. */
        printf("bcmgenet: DMA stop timeout, keeping buffers pinned\n");
        return;
      }
    }
    for (auto page : pages_) {
      if (page != nullptr) {
        pmm.free(page);
      }
    }
  }

  const char* name() const override { return "eth0"; }
  void mac(uint8_t out[6]) const override { memcpy(out, mac_, 6); }
  KStatus transmit(std::span<const uint8_t> frame) override;
  bool prepare(const uint8_t address[6]);
  void start();
  void update_link();
  void receive();

 private:
  /* One page per slot: RX in the first half, TX in the second. */
  uint8_t* pages_[kSlots]{};
  uint8_t mac_[6]{};
  uint16_t rx_ = 0, tx_ = 0;
  unsigned mode_ = 0;
};

bool Ethernet::prepare(const uint8_t address[6]) {
  memcpy(mac_, address, 6);
  constexpr uint8_t empty[6]{};
  if (memcmp(mac_, empty, 6) == 0) {
    uint32_t hi = read_reg(kMac0), lo = read_reg(kMac1) & 0xffff;
    if ((hi | lo) == 0 || (hi & (1u << 24))) {
      printf("bcmgenet: no firmware MAC address\n");
      return false;
    }
    for (unsigned i = 0; i < 4; ++i) {
      mac_[i] = hi >> (24 - 8 * i);
    }
    mac_[4] = lo >> 8;
    mac_[5] = lo;
  }
  reset_mac();
  if (!setup_phy()) {
    printf("bcmgenet: MDIO setup failed\n");
    return false;
  }
  for (auto& page : pages_) {
    auto p = pmm.alloc(PageUse::Dma);
    if (!p) {
      return false;
    }
    page = static_cast<uint8_t*>(*p);
    sync_buffer(page, kBuffer, true);
  }
  return true;
}

void Ethernet::start() {
  write_reg(kMac0, (uint32_t(mac_[0]) << 24) | (mac_[1] << 16) |
                       (mac_[2] << 8) | mac_[3]);
  write_reg(kMac1, (mac_[4] << 8) | mac_[5]);
  rx_ = setup_ring(kRxRing);
  tx_ = setup_ring(kTxRing);
  for (unsigned i = 0; i < kSlots; ++i) {
    uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(pages_[i]));
    unsigned rx = kRxDesc + i * kDescBytes;
    unsigned tx = kTxDesc + i * kDescBytes;
    write_reg(rx + 4, pa);
    write_reg(rx + 8, pa >> 32);
    write_reg(rx, (kBuffer << 16) | 0x8000);
    write_reg(tx + 4, pa + kBuffer);
    write_reg(tx + 8, (pa + kBuffer) >> 32);
  }
  cpu_dma_barrier();
  write_reg(kIrqClear, ~0u);
  write_reg(kTxRing + kDmaControl, kDmaEnable);
  write_reg(kRxRing + kDmaControl, kDmaEnable);
  write_reg(kUnmask, kRxDone);
  Intc::enable_irq(BOARD_IRQ_GENET);
  printf("bcmgenet: eth0 %02x:%02x:%02x:%02x:%02x:%02x\n",
         mac_[0], mac_[1], mac_[2], mac_[3], mac_[4], mac_[5]);
  update_link();
}

void Ethernet::update_link() {
  /* BMSR link-down latches until read. AUX status encodes speed/duplex. */
  if (mdio(1) < 0) {
    return;
  }
  int status = mdio(1);
  if (status < 0 || status == 0xffff) {
    return;
  }
  int aux = (status & 0x24) == 0x24 ? mdio(0x19) : 0;
  if (aux < 0 || aux == 0xffff) {
    return;
  }
  unsigned mode = (aux >> 8) & 7;
  if (mode == mode_ || mode == 4) {
    return;
  }
  mode_ = mode;
  write_reg(kCommand, 0);
  unsigned rgmii = (read_reg(kRgmii) & ~0x30u) | (1u << 16) | (1u << 6);
  write_reg(kRgmii, rgmii | (mode ? 0x10u : 0));
  if (!mode) {
    printf("bcmgenet: eth0 link down\n");
    return;
  }
  unsigned speed = mode >= 6 ? 2 : mode >= 3 ? 1 : 0;
  bool full = mode == 7 || mode == 5 || mode == 2;
  write_reg(kCommand, (speed << 2) | (full ? 0 : 1u << 10) | 3u);
  printf("bcmgenet: eth0 link up %u Mbps %s duplex\n",
         speed == 2 ? 1000u : speed == 1 ? 100u : 10u, full ? "full" : "half");
}

KStatus Ethernet::transmit(std::span<const uint8_t> frame) {
  if (frame.size() < 14 || frame.size() > 1518) {
    return kerr(KError::Inval);
  }
  IrqSave lock;
  uint16_t used = static_cast<uint16_t>(tx_ - read_reg(kTxRing + kHwIndex));
  if (!mode_ || used >= kSlots) {
    return kerr(KError::Again);
  }
  unsigned slot = tx_ % kSlots;
  uint8_t* buf = pages_[slot] + kBuffer;
  size_t len = frame.size() < 60 ? 60 : frame.size();
  memcpy(buf, frame.data(), frame.size());
  memset(buf + frame.size(), 0, len - frame.size());
  sync_buffer(buf, len, false);
  write_reg(kTxDesc + slot * kDescBytes,
            (len << 16) | kWholeFrame | (0x3fu << 7) | 0x40u);  // append FCS
  cpu_dma_barrier();
  write_reg(kTxRing + kSwIndex, ++tx_);
  return kok();
}

void Ethernet::receive() {
  /* Bound work per IRQ. The timer also drains any outstanding backlog. */
  uint16_t producer = read_reg(kRxRing + kHwIndex) & 0xffff;
  for (unsigned n = 0; rx_ != producer && n < 32; ++n) {
    unsigned slot = rx_ % kSlots;
    unsigned status = read_reg(kRxDesc + slot * kDescBytes);
    unsigned len = (status >> 16) & 0xfff;
    /* LG (bit 4) is set when the frame exceeds the programmed max, but the
     * bytes are in this buffer when SOP and EOP are both set and the length
     * fits. OV, CRC, RXER and NO (bits 0-3) are dropped. */
    constexpr unsigned kRxFatal = 0xfu;
    if ((status & (kWholeFrame | kRxFatal)) == kWholeFrame &&
        len >= 14 + kRxPad && len <= kBuffer) {
      uint8_t* buf = pages_[slot];
      cpu_dma_barrier();
      sync_buffer(buf, len, true);
      Ipv4::input(this, std::span<const uint8_t>(buf + kRxPad, len - kRxPad));
    }
    /* RX buffers are only read by the stack. Release after input returns. */
    cpu_dma_barrier();
    write_reg(kRxRing + kSwIndex, ++rx_);
  }
}

void rx_irq(void* arg) {
  write_reg(kIrqClear, kRxDone);
  static_cast<Ethernet*>(arg)->receive();
}

}  // namespace

namespace Genet {
bool stop_dma() {
  write_reg(kMask, ~0u);
  write_reg(kCommand, 0);
  write_reg(kTxRing + kDmaControl, 0);
  write_reg(kRxRing + kDmaControl, 0);
  const uint64_t end = timer.monotonic_ns() + 1000000;
  while (!(read_reg(kRxRing + kDmaStatus) & read_reg(kTxRing + kDmaStatus) &
           kDmaDisabled)) {
    if (timer.monotonic_ns() >= end) {
      return false;
    }
  }
  cpu_dma_barrier();
  return true;
}

int init() {
  /* daveos.netnic (or svc_netnic=True): a userspace genetd owns the hardware
   * instead (Phase D2); leave the controller untouched for it to program. */
  if (DAVEOS_CONFIG_SVC_NETNIC || Cmdline::has("daveos.netnic")) {
    printf("bcmgenet: skipped, userspace NIC driver selected\n");
    return 0;
  }
  if (kSafetyBuild) {
    printf("bcmgenet: DMA disabled on the safety overlay\n");
    return 0;
  }
  uint8_t address[6]{};
  if (!Cmdline::ethernet_mac(address)) {
    printf("bcmgenet: controller not present in device tree\n");
    return 0;
  }
  uint32_t revision = read_reg(0);
  if (((revision >> 24) & 15) != 6) {
    printf("bcmgenet: unsupported revision %08x\n", revision);
    return -1;
  }
  std::unique_ptr<Ethernet> nic(new (std::nothrow) Ethernet{});
  if (!nic || !nic->prepare(address)) {
    return -1;
  }
  /* No DMA or IRQs until registration succeeds. The built-in lives for
   * the lifetime of the kernel, owned by NetRegistry. */
  Ethernet* ptr = nic.get();
  if (!NetRegistry::add(std::move(nic))) {
    return -1;
  }
  if (!IrqRegistry::register_irq(BOARD_IRQ_GENET, rx_irq, ptr, "genet")) {
    NetRegistry::remove("eth0");
    return -1;
  }
  device = ptr;
  device->start();
  return 0;
}

void service(uint64_t now_ns) {
  if (!device) {
    return;
  }
  if (now_ns >= next_link_check) {
    next_link_check = now_ns + 500000000;
    device->update_link();
  }
  device->receive();
}
}  // namespace Genet
#endif
