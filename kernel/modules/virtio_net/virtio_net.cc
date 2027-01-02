/*
 * Loadable virtio-mmio net driver (modern / version 2) for QEMU virt.
 * C++ NetDevice plugin registered via daveos_net_add.
 */
#include "kmod_api.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <span>

namespace {

constexpr uint32_t VIRTIO_MAGIC = 0x74726976u;
constexpr uint32_t VIRTIO_VERSION_MODERN = 2;
constexpr uint32_t VIRTIO_DEV_NET = 1;

constexpr uint32_t VIRTIO_STATUS_ACK = 1;
constexpr uint32_t VIRTIO_STATUS_DRIVER = 2;
constexpr uint32_t VIRTIO_STATUS_FEATURES_OK = 8;
constexpr uint32_t VIRTIO_STATUS_DRIVER_OK = 4;
constexpr uint32_t VIRTIO_STATUS_FAILED = 128;

constexpr uint32_t VIRTIO_NET_F_MAC = 5;
constexpr uint32_t VIRTIO_NET_F_MRG_RXBUF = 15;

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

constexpr uint16_t VIRTQ_DESC_F_WRITE = 2;

/* Per-slot buffer pages; queue rings still fit in one page at this depth. */
constexpr uint16_t QUEUE_SIZE = 128;
constexpr size_t k_page_size = 4096;
constexpr size_t k_max_frame = 1514;
/* Ethernet minimum without FCS; shorter frames are dropped by QEMU/SLIRP. */
constexpr size_t k_min_frame = 60;

struct VirtqDesc {
  uint64_t addr;
  uint32_t len;
  uint16_t flags;
  uint16_t next;
};

struct VirtqAvail {
  uint16_t flags;
  uint16_t idx;
  uint16_t ring[QUEUE_SIZE];
  uint16_t used_event;
};

struct VirtqUsedElem {
  uint32_t id;
  uint32_t len;
};

struct VirtqUsed {
  uint16_t flags;
  uint16_t idx;
  VirtqUsedElem ring[QUEUE_SIZE];
  uint16_t avail_event;
};

/* Modern virtio-net hdr including num_buffers; negotiate MRG_RXBUF so the
 * device strips the same 12 bytes we prepend (a 10-byte hdr shifted the
 * Ethernet MAC on the wire by 2 and broke ARP/DHCP/ICMP). */
struct VirtioNetHdr {
  uint8_t flags;
  uint8_t gso_type;
  uint16_t hdr_len;
  uint16_t gso_size;
  uint16_t csum_start;
  uint16_t csum_offset;
  uint16_t num_buffers;
};
static_assert(sizeof(VirtioNetHdr) == 12, "virtio-net hdr with num_buffers");

struct QueueLayout {
  VirtqDesc desc[QUEUE_SIZE];
  VirtqAvail avail;
  uint8_t pad0[2];
  VirtqUsed used;
};

struct RxSlot {
  VirtioNetHdr hdr;
  uint8_t data[k_max_frame];
};

struct TxSlot {
  VirtioNetHdr hdr;
  uint8_t data[k_max_frame];
};

static_assert(sizeof(QueueLayout) <= k_page_size);
static_assert(sizeof(RxSlot) <= k_page_size);
static_assert(sizeof(TxSlot) <= k_page_size);

uint32_t mmio_read(volatile uint32_t* mmio, uint32_t reg) { return mmio[reg]; }

void mmio_write(volatile uint32_t* mmio, uint32_t reg, uint32_t val) {
  mmio[reg] = val;
}

void write_pa64(volatile uint32_t* mmio, uint32_t low_reg, uint64_t pa) {
  mmio_write(mmio, low_reg, static_cast<uint32_t>(pa));
  mmio_write(mmio, low_reg + 1, static_cast<uint32_t>(pa >> 32));
}

class VirtioNet final : public NetDevice {
 public:
  VirtioNet() = default;
  ~VirtioNet() override { shutdown_hw(); }

  [[nodiscard]] bool probe_and_init();
  void start();

  [[nodiscard]] const char* name() const override { return "virtio-net0"; }

  void mac(uint8_t out[6]) const override {
    if (out != nullptr) {
      memcpy(out, mac_, 6);
    }
  }

  [[nodiscard]] KStatus transmit(std::span<const uint8_t> frame) override;

  void handle_irq();

 private:
  [[nodiscard]] bool init_device(uintptr_t va, uint32_t slot);
  [[nodiscard]] bool setup_queue(uint32_t qidx, void* qpage);
  void post_rx(uint16_t slot);
  void drain_rx();
  void drain_tx();
  void free_pages();
  void shutdown_hw();
  void log_mac() const;

  volatile uint32_t* mmio_ = nullptr;
  uint32_t slot_ = 0;
  uint32_t irq_ = 0;
  uint8_t mac_[6]{};
  void* rx_qpage_ = nullptr;
  void* tx_qpage_ = nullptr;
  void* rx_slots_[QUEUE_SIZE]{};
  void* tx_slots_[QUEUE_SIZE]{};
  uint16_t rx_avail_ = 0;
  uint16_t tx_avail_ = 0;
  uint16_t rx_last_used_ = 0;
  uint16_t tx_last_used_ = 0;
  bool draining_rx_ = false;
  uint32_t rx_packets_ = 0;
  uint32_t tx_packets_ = 0;
  bool ready_ = false;
};

void irq_trampoline(void* arg) {
  if (arg != nullptr) {
    static_cast<VirtioNet*>(arg)->handle_irq();
  }
}

void VirtioNet::log_mac() const {
  char buf[] = "virtio-net: mac xx:xx:xx:xx:xx:xx\n";
  char* p = buf + 16;
  auto nibble = [](char* out, uint8_t v) {
    *out = static_cast<char>(v < 10 ? '0' + v : 'a' + (v - 10));
  };
  for (int i = 0; i < 6; i++) {
    nibble(p, static_cast<uint8_t>(mac_[i] >> 4));
    nibble(p + 1, static_cast<uint8_t>(mac_[i] & 0xf));
    p += 3;
  }
  daveos_kmod_log(buf);
}

bool VirtioNet::setup_queue(uint32_t qidx, void* qpage) {
  mmio_write(mmio_, REG_QUEUE_SEL, qidx);
  uint32_t qmax = mmio_read(mmio_, REG_QUEUE_NUM_MAX);
  if (qmax < QUEUE_SIZE) {
    return false;
  }
  mmio_write(mmio_, REG_QUEUE_NUM, QUEUE_SIZE);
  memset(qpage, 0, k_page_size);
  uintptr_t qpa = daveos_virt_to_phys(reinterpret_cast<uintptr_t>(qpage));
  write_pa64(mmio_, REG_QUEUE_DESC_LOW, qpa);
  write_pa64(mmio_, REG_QUEUE_DRIVER_LOW,
             qpa + offsetof(QueueLayout, avail));
  write_pa64(mmio_, REG_QUEUE_DEVICE_LOW, qpa + offsetof(QueueLayout, used));
  mmio_write(mmio_, REG_QUEUE_READY, 1);
  return true;
}

void VirtioNet::post_rx(uint16_t slot) {
  auto* q = static_cast<QueueLayout*>(rx_qpage_);
  auto* b = static_cast<RxSlot*>(rx_slots_[slot]);
  memset(b, 0, sizeof(*b));
  uintptr_t bpa = daveos_virt_to_phys(reinterpret_cast<uintptr_t>(b));

  q->desc[slot].addr = bpa;
  q->desc[slot].len = static_cast<uint32_t>(sizeof(*b));
  q->desc[slot].flags = VIRTQ_DESC_F_WRITE;
  q->desc[slot].next = 0;

  uint16_t idx = rx_avail_;
  q->avail.ring[idx % QUEUE_SIZE] = slot;
  daveos_memory_barrier();
  rx_avail_ = static_cast<uint16_t>(idx + 1);
  q->avail.idx = rx_avail_;
  daveos_memory_barrier();
  mmio_write(mmio_, REG_QUEUE_SEL, 0);
  mmio_write(mmio_, REG_QUEUE_NOTIFY, 0);
}

void VirtioNet::drain_rx() {
  if (draining_rx_) {
    return;
  }
  draining_rx_ = true;
  auto* q = static_cast<QueueLayout*>(rx_qpage_);
  while (rx_last_used_ != q->used.idx) {
    daveos_memory_barrier();
    uint16_t u = static_cast<uint16_t>(rx_last_used_ % QUEUE_SIZE);
    uint32_t id = q->used.ring[u].id;
    uint32_t len = q->used.ring[u].len;
    rx_packets_++;
    rx_last_used_ = static_cast<uint16_t>(rx_last_used_ + 1);
    if (id < QUEUE_SIZE) {
      auto* b = static_cast<RxSlot*>(rx_slots_[id]);
      if (len > sizeof(VirtioNetHdr)) {
        size_t flen = static_cast<size_t>(len) - sizeof(VirtioNetHdr);
        if (flen > k_max_frame) {
          flen = k_max_frame;
        }
        daveos_net_rx(this, b->data, flen);
      }
      post_rx(static_cast<uint16_t>(id));
    }
  }
  draining_rx_ = false;
}

void VirtioNet::drain_tx() {
  auto* q = static_cast<QueueLayout*>(tx_qpage_);
  while (tx_last_used_ != q->used.idx) {
    daveos_memory_barrier();
    tx_last_used_ = static_cast<uint16_t>(tx_last_used_ + 1);
  }
}

void VirtioNet::handle_irq() {
  if (mmio_ == nullptr) {
    return;
  }
  uint32_t isr = mmio_read(mmio_, REG_INTERRUPT_STATUS);
  if (isr != 0) {
    mmio_write(mmio_, REG_INTERRUPT_ACK, isr);
  }
  // A previous module load may have left the line enabled.
  if (!ready_) return;
  drain_rx();
  drain_tx();
}

KStatus VirtioNet::transmit(std::span<const uint8_t> frame) {
  if (frame.empty() || frame.size() > k_max_frame || mmio_ == nullptr) {
    return kerr(KError::Inval);
  }
  drain_tx();

  uint16_t in_flight = static_cast<uint16_t>(tx_avail_ - tx_last_used_);
  if (in_flight >= QUEUE_SIZE) {
    return kerr(KError::Again);
  }

  uint16_t slot = static_cast<uint16_t>(tx_avail_ % QUEUE_SIZE);
  auto* q = static_cast<QueueLayout*>(tx_qpage_);
  auto* b = static_cast<TxSlot*>(tx_slots_[slot]);
  memset(&b->hdr, 0, sizeof(b->hdr));
  b->hdr.num_buffers = 1;
  memcpy(b->data, frame.data(), frame.size());
  size_t wire_len = frame.size();
  if (wire_len < k_min_frame) {
    memset(b->data + wire_len, 0, k_min_frame - wire_len);
    wire_len = k_min_frame;
  }

  uintptr_t bpa = daveos_virt_to_phys(reinterpret_cast<uintptr_t>(b));
  q->desc[slot].addr = bpa;
  q->desc[slot].len =
      static_cast<uint32_t>(sizeof(VirtioNetHdr) + wire_len);
  q->desc[slot].flags = 0;
  q->desc[slot].next = 0;

  uint16_t idx = tx_avail_;
  q->avail.ring[idx % QUEUE_SIZE] = slot;
  daveos_memory_barrier();
  tx_avail_ = static_cast<uint16_t>(idx + 1);
  q->avail.idx = tx_avail_;
  daveos_memory_barrier();
  mmio_write(mmio_, REG_QUEUE_SEL, 1);
  mmio_write(mmio_, REG_QUEUE_NOTIFY, 1);

  for (unsigned spin = 0; spin < 1000000u; spin++) {
    daveos_memory_barrier();
    if (tx_last_used_ != q->used.idx) {
      break;
    }
  }
  drain_tx();
  /* Pick up any RX that completed while we spun (ARP replies, etc.). */
  drain_rx();
  tx_packets_++;
  return kok();
}

void VirtioNet::free_pages() {
  if (rx_qpage_ != nullptr) {
    daveos_pmm_free(rx_qpage_);
    rx_qpage_ = nullptr;
  }
  if (tx_qpage_ != nullptr) {
    daveos_pmm_free(tx_qpage_);
    tx_qpage_ = nullptr;
  }
  for (uint16_t i = 0; i < QUEUE_SIZE; i++) {
    if (rx_slots_[i] != nullptr) {
      daveos_pmm_free(rx_slots_[i]);
      rx_slots_[i] = nullptr;
    }
    if (tx_slots_[i] != nullptr) {
      daveos_pmm_free(tx_slots_[i]);
      tx_slots_[i] = nullptr;
    }
  }
}

void VirtioNet::shutdown_hw() {
  if (mmio_ != nullptr) {
    ready_ = false;
    mmio_write(mmio_, REG_STATUS, 0);
    daveos_memory_barrier();
    daveos_unregister_irq(irq_);
    mmio_ = nullptr;
  }
  free_pages();
}

bool VirtioNet::init_device(uintptr_t va, uint32_t slot) {
  // The userspace driver also reserves this IRQ before touching the device.
  // Leave mmio_ null on conflict so rollback cannot reset its hardware.
  irq_ = daveos_virtio_irq_base() + slot;
  if (daveos_irq_register(irq_, irq_trampoline, this) != 0) return false;
  mmio_ = reinterpret_cast<volatile uint32_t*>(va);
  slot_ = slot;

  mmio_write(mmio_, REG_STATUS, 0);
  mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_ACK);
  mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER);

  mmio_write(mmio_, REG_DEVICE_FEATURES_SEL, 0);
  uint32_t f0 = mmio_read(mmio_, REG_DEVICE_FEATURES);
  mmio_write(mmio_, REG_DEVICE_FEATURES_SEL, 1);
  (void)mmio_read(mmio_, REG_DEVICE_FEATURES);

  uint32_t want0 = 0;
  if ((f0 & (1u << VIRTIO_NET_F_MAC)) != 0) {
    want0 |= (1u << VIRTIO_NET_F_MAC);
  }
  if ((f0 & (1u << VIRTIO_NET_F_MRG_RXBUF)) != 0) {
    want0 |= (1u << VIRTIO_NET_F_MRG_RXBUF);
  }
  mmio_write(mmio_, REG_DRIVER_FEATURES_SEL, 0);
  mmio_write(mmio_, REG_DRIVER_FEATURES, want0);
  mmio_write(mmio_, REG_DRIVER_FEATURES_SEL, 1);
  mmio_write(mmio_, REG_DRIVER_FEATURES, 1u); /* VERSION_1 */

  uint32_t st = mmio_read(mmio_, REG_STATUS) | VIRTIO_STATUS_FEATURES_OK;
  mmio_write(mmio_, REG_STATUS, st);
  if ((mmio_read(mmio_, REG_STATUS) & VIRTIO_STATUS_FEATURES_OK) == 0) {
    mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_FAILED);
    return false;
  }

  uint32_t w0 = mmio_read(mmio_, REG_CONFIG);
  uint32_t w1 = mmio_read(mmio_, REG_CONFIG + 1);
  mac_[0] = static_cast<uint8_t>(w0);
  mac_[1] = static_cast<uint8_t>(w0 >> 8);
  mac_[2] = static_cast<uint8_t>(w0 >> 16);
  mac_[3] = static_cast<uint8_t>(w0 >> 24);
  mac_[4] = static_cast<uint8_t>(w1);
  mac_[5] = static_cast<uint8_t>(w1 >> 8);

  rx_qpage_ = daveos_pmm_alloc();
  tx_qpage_ = daveos_pmm_alloc();
  if (rx_qpage_ == nullptr || tx_qpage_ == nullptr) {
    mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_FAILED);
    return false;
  }
  for (uint16_t i = 0; i < QUEUE_SIZE; i++) {
    rx_slots_[i] = daveos_pmm_alloc();
    tx_slots_[i] = daveos_pmm_alloc();
    if (rx_slots_[i] == nullptr || tx_slots_[i] == nullptr) {
      mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_FAILED);
      return false;
    }
  }

  if (!setup_queue(0, rx_qpage_) || !setup_queue(1, tx_qpage_)) {
    mmio_write(mmio_, REG_STATUS, VIRTIO_STATUS_FAILED);
    return false;
  }

  rx_avail_ = 0;
  tx_avail_ = 0;
  rx_last_used_ = 0;
  tx_last_used_ = 0;

  /* DRIVER_OK before QUEUE_NOTIFY (virtio forbids notify before this). */
  st = mmio_read(mmio_, REG_STATUS) | VIRTIO_STATUS_DRIVER_OK;
  mmio_write(mmio_, REG_STATUS, st);

  for (uint16_t i = 0; i < QUEUE_SIZE; i++) {
    post_rx(i);
  }

  return true;
}

void VirtioNet::start() {
  // Only a registered device may pass its pointer to the network stack.
  ready_ = true;
  daveos_irq_enable(irq_);
  drain_rx();  // An early interrupt may have been acknowledged during setup.
}

bool VirtioNet::probe_and_init() {
  uintptr_t base = daveos_virtio_mmio_base();
  uint32_t size = daveos_virtio_mmio_size();
  uint32_t count = daveos_virtio_mmio_count();

  for (uint32_t i = 0; i < count; i++) {
    uintptr_t va = base + static_cast<uintptr_t>(i) * static_cast<uintptr_t>(size);
    auto* mmio = reinterpret_cast<volatile uint32_t*>(va);
    if (mmio_read(mmio, REG_MAGIC) != VIRTIO_MAGIC) {
      continue;
    }
    if (mmio_read(mmio, REG_VERSION) != VIRTIO_VERSION_MODERN) {
      continue;
    }
    if (mmio_read(mmio, REG_DEVICE_ID) != VIRTIO_DEV_NET) {
      continue;
    }
    if (!init_device(va, i)) {
      daveos_kmod_log("virtio-net: found device but init failed\n");
      shutdown_hw();
      continue;
    }
    daveos_kmod_log("virtio-net: mmio ok\n");
    log_mac();
    return true;
  }
  daveos_kmod_log(
      "virtio-net: no device (need QEMU -device virtio-net-device)\n");
  return false;
}

}  // namespace

extern "C" {

const char daveos_mod_name[] = "virtio_net";

int daveos_mod_init() {
  void* mem = daveos_malloc(sizeof(VirtioNet));
  if (mem == nullptr) {
    return -1;
  }
  auto* nic = new (mem) VirtioNet();
  if (!nic->probe_and_init()) {
    nic->~VirtioNet();
    daveos_free(mem);
    return -1;
  }
  // NetRegistry takes ownership even on failure, including a duplicate name.
  if (daveos_net_add(nic) != 0) return -1;
  nic->start();
  return 0;
}

void daveos_mod_exit() {
  daveos_net_remove("virtio-net0");
  daveos_kmod_log("virtio-net: unloaded\n");
}

}  // extern "C"
