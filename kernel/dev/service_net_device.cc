/*
 * Userspace NIC devices (Phase D2): a NetDevice whose TX frames go to a
 * driver process over the endpoint's tx_frames channel and whose RX
 * frames arrive on rx_frames. The frame buffers are the channel slots
 * themselves, so the NIC DMAs directly into (RX) and out of (TX) shared
 * memory. The kernel writes descriptor addresses for the driver
 * (service_nic_dma_addr). The driver does the cache maintenance around DMA.
 *
 * TX runs in caller context (process or timer IRQ), so transmit() only
 * publishes into a free slot and returns Again when the driver is
 * behind; it never sleeps and never allocates. RX runs from the timer
 * tick, like the GENET builtin: take a message, copy the frame into
 * kernel memory (the driver still maps the slot and could rewrite it),
 * release the slot, and only then parse the private copy.
 */

#include "dev/service_net.h"

#include "board.h"
#include "cpu.h"
#include "genet.h"
#include "irqsave.h"
#include "ipv4.h"
#include "net.h"
#include "service_endpoint.h"
#include "timer.h"

#include <atomic>
#include <new>
#include <stdio.h>
#include <string.h>

namespace {

constexpr size_t kRxPrefixVirtio = 12; /* virtio-net header (MRG_RXBUF) */
constexpr size_t kRxPrefixGenet = 2;   /* GENET RX pad */
constexpr size_t kMaxFrame = DAVEOS_NIC_SLOT_SIZE - DAVEOS_NIC_TX_HEADROOM;
constexpr int kMaxDevices = 4;
constexpr int kRxPerTick = 16;

std::atomic<ServiceEndpoint*> g_endpoints[kMaxDevices]{};

class ServiceNetDevice final : public NetDevice {
 public:
  ServiceNetDevice(KRefPtr<ServiceEndpoint> ep, const char* name,
                   const uint8_t mac[6])
      : ep_(std::move(ep)) {
    std::memcpy(name_, name, strnlen(name, sizeof(name_)));
    std::memcpy(mac_, mac, 6);
  }

  [[nodiscard]] const char* name() const override { return name_; }
  void mac(uint8_t out[6]) const override {
    if (out != nullptr) {
      std::memcpy(out, mac_, 6);
    }
  }

  [[nodiscard]] KStatus transmit(std::span<const uint8_t> frame) override {
    if (!ep_->nic_active() || ep_->dead()) {
      return kerr(KError::Io);
    }
    if (frame.size() < 14 || frame.size() > kMaxFrame) {
      return kerr(KError::Inval);
    }
    static constexpr uint8_t kHeadroom[DAVEOS_NIC_TX_HEADROOM]{};
    {
      /* publish copies head+tail into the slot; the tail copyin branch is
       * avoided by passing the kernel frame as a kernel tail. */
      IrqSave lock;
      /* Again when the driver has every slot. */
      return ep_->tx_frames().publish(
          kHeadroom, sizeof(kHeadroom),
          reinterpret_cast<uintptr_t>(frame.data()), frame.size(),
          /*tail_is_kernel=*/true);
    }
  }

 private:
  KRefPtr<ServiceEndpoint> ep_;
  char name_[16]{};
  uint8_t mac_[6]{};
};

bool slot_store(ServiceEndpoint* ep) {
  for (int i = 0; i < kMaxDevices; i++) {
    ServiceEndpoint* expected = nullptr;
    if (g_endpoints[i].compare_exchange_strong(expected, ep)) {
      return true;
    }
  }
  return false;
}

void slot_clear(ServiceEndpoint* ep) {
  for (int i = 0; i < kMaxDevices; i++) {
    ServiceEndpoint* cur = g_endpoints[i].load(std::memory_order_acquire);
    if (cur == ep) {
      g_endpoints[i].compare_exchange_strong(cur, nullptr);
      ep->put(); /* balances slot_store's ref */
      return;
    }
  }
}

void nic_shutdown_hook(ServiceEndpoint* ep) {
  if (!ep->nic_deactivate()) {
    return;
  }
  char name[16]{};
  std::memcpy(name, ep->nic_name(), sizeof(name));
  slot_clear(ep);
  NetRegistry::remove(name);
}

void drain_rx(ServiceEndpoint& ep) {
  /* Only the timer interrupt on CPU 0 gets here, and it does not nest. */
  static uint8_t copy[DAVEOS_NIC_SLOT_SIZE];
  NetDevice* dev = NetRegistry::find(ep.nic_name());
  if (dev == nullptr) {
    return;
  }
  const size_t strip =
      ep.nic_kind() == DAVEOS_NIC_KIND_VIRTIO ? kRxPrefixVirtio : kRxPrefixGenet;
  auto& rx = ep.rx_frames();
  for (int n = 0; n < kRxPerTick; n++) {
    subspace::PrivateChannel::Message msg{};
    size_t flen = 0;
    subspace::PrivateChannel::Taken taken;
    {
      IrqSave lock;
      taken = rx.take(&msg);
      if (taken == subspace::PrivateChannel::Taken::Message) {
        /* Copy before release and before parsing: the slot is shared
         * with an untrusted process until released. */
        if (msg.size > strip && msg.size <= DAVEOS_NIC_SLOT_SIZE) {
          flen = msg.size - strip;
          std::memcpy(copy, msg.data + strip, flen);
        }
        rx.release(msg);
      }
    }
    if (taken == subspace::PrivateChannel::Taken::Empty) {
      break;
    }
    if (flen == 0) {
      continue; /* corrupt slot (already released) or short frame */
    }
    if (NetRegistry::find(ep.nic_name()) == dev) {
      Ipv4::input(dev, {copy, flen});
    }
  }
}

bool valid_name(const char* name) {
  if (name == nullptr || name[0] == '\0' ||
      strnlen(name, 16) >= 16 || std::strcmp(name, "lo") == 0) {
    return false;
  }
  for (const char* p = name; *p != '\0'; p++) {
    const char c = *p;
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_';
    if (!ok) {
      return false;
    }
  }
  return true;
}

}  // namespace

KStatus service_nic_announce(ServiceEndpoint& ep,
                             const DaveosServiceNicAnnounce& req) {
  if (!ep.is_nic()) {
    return kerr(KError::Inval);
  }
  if (ep.dead()) {
    return kerr(KError::Io);
  }
  if (req.kind != DAVEOS_NIC_KIND_VIRTIO &&
      req.kind != DAVEOS_NIC_KIND_GENET) {
    return kerr(KError::Inval);
  }
  if (req.mtu > 1500) {
    return kerr(KError::Inval);
  }
  char name[16]{};
  std::memcpy(name, req.name, sizeof(name));
  if (!valid_name(name)) {
    return kerr(KError::Inval);
  }
  bool mac_zero = true;
  for (uint8_t b : req.mac) {
    mac_zero = mac_zero && b == 0;
  }
  if (mac_zero || (req.mac[0] & 1u) != 0) {
    return kerr(KError::Inval);
  }
  if (ep.nic_active()) {
    return kerr(KError::Busy);
  }

  auto* dev = new (std::nothrow)
      ServiceNetDevice(KRefPtr<ServiceEndpoint>::share(&ep), name, req.mac);
  if (dev == nullptr) {
    return kerr(KError::Nomem);
  }
  std::unique_ptr<NetDevice> holder(dev);
  if (auto st = NetRegistry::add(std::move(holder)); !st) {
    return st;
  }
  ep.ref(); /* the timer list's reference, dropped by slot_clear */
  if (!slot_store(&ep)) {
    ep.put();
    NetRegistry::remove(name);
    return kerr(KError::Busy);
  }
  /* Last: from here a shutdown undoes all of the above. */
  ep.set_nic_shutdown_hook(&nic_shutdown_hook);
  if (!ep.nic_activate(name, req.kind)) {
    slot_clear(&ep);
    NetRegistry::remove(name);
    return kerr(KError::Busy);
  }
  printf("servicenet: %s registered (kind %u)\n", name, req.kind);
  return kok();
}

bool service_nic_quiesce(uint32_t written) {
#if BOARD_VIRTIO_MMIO_COUNT > 0
  constexpr uintptr_t kStatus = 0x70; /* 0 resets, and reads 0 when done */
  bool stopped = true;
  for (uint32_t i = 0; i < BOARD_VIRTIO_MMIO_COUNT && i < 32u; i++) {
    if ((written & (1u << i)) == 0) {
      continue;
    }
    auto* status = reinterpret_cast<volatile uint32_t*>(phys_to_virt(
        BOARD_VIRTIO_MMIO_BASE_PHYS + i * BOARD_VIRTIO_MMIO_SIZE + kStatus));
    *status = 0;
    const uint64_t end = timer.monotonic_ns() + 1000000;
    while (*status != 0 && timer.monotonic_ns() < end) {
    }
    stopped = stopped && *status == 0;
  }
  cpu_dma_barrier();
  return stopped;
#elif defined(BOARD_GENET_BASE_PHYS)
  (void)written;
  return Genet::stop_dma();
#else
  (void)written;
  return false;
#endif
}

KStatus service_nic_dma_addr(ServiceEndpoint& ep,
                             const DaveosServiceNicDmaAddr& req) {
  if (!ep.is_nic() || ep.dead()) {
    return kerr(KError::Io);
  }
  uintptr_t addr = 0;
  switch (req.src_kind) {
    case DAVEOS_NIC_ADDR_SRC_RX_SLOT: {
      auto r = ep.rx_frames().publisher_pa(static_cast<int>(req.src_id),
                                           req.src_off);
      if (!r) {
        return kerr(r.error());
      }
      addr = *r;
      break;
    }
    case DAVEOS_NIC_ADDR_SRC_TX_SLOT: {
      auto r = ep.tx_frames().subscriber_pa(static_cast<int>(req.src_id),
                                            req.src_off);
      if (!r) {
        return kerr(r.error());
      }
      addr = *r;
      break;
    }
    case DAVEOS_NIC_ADDR_SRC_DMA: {
      auto r = ep.grants().dma_pa(req.src_id, req.src_off);
      if (!r) {
        return kerr(r.error());
      }
      addr = *r;
      break;
    }
    default:
      return kerr(KError::Inval);
  }
  switch (req.dst_kind) {
    case DAVEOS_NIC_ADDR_DST_DMA:
      return ep.grants().dma_write_u64(req.dst_id, req.dst_off,
                                       static_cast<uint64_t>(addr));
    case DAVEOS_NIC_ADDR_DST_MMIO: {
      if (req.shift != 0 && req.shift != 32) {
        return kerr(KError::Inval);
      }
      DaveosServiceMmioRw rw{};
      rw.grant_id = req.dst_id;
      rw.offset = req.dst_off;
      rw.width = 4;
      rw.is_write = 1;
      rw.value = static_cast<uint32_t>(addr >> req.shift);
      return ep.grants().mmio_rw(&rw);
    }
    default:
      return kerr(KError::Inval);
  }
}

void service_nic_service(uint64_t now_ns) {
  (void)now_ns;
  for (int i = 0; i < kMaxDevices; i++) {
    ServiceEndpoint* raw =
        g_endpoints[i].load(std::memory_order_acquire);
    if (raw == nullptr) {
      continue;
    }
    auto pin = KRefPtr<ServiceEndpoint>::share(raw);
    if (g_endpoints[i].load(std::memory_order_acquire) != raw ||
        !pin->nic_active() || pin->dead()) {
      continue;
    }
    drain_rx(*pin);
  }
}
