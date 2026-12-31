/*
 * NIC registration and DMA authority. The device is visible to NETIF,
 * but the frame path runs directly between the NIC process and netd.
 */

#include "dev/service_net.h"
#include "dev/service_peer.h"
#include "dev/service_transport.h"
#include "dev/service_wifi.h"

#include "board.h"
#include "cpu.h"
#include "genet.h"
#include "net.h"
#include "service_endpoint.h"
#include "timer.h"

#include <atomic>
#include <new>
#include <stdio.h>
#include <string.h>

namespace {

class ServiceNetDevice final : public NetDevice {
 public:
  ServiceNetDevice(const char* name, const uint8_t mac[6]) {
    std::memcpy(name_, name, strnlen(name, sizeof(name_)));
    std::memcpy(mac_, mac, 6);
  }

  [[nodiscard]] const char* name() const override { return name_; }
  void mac(uint8_t out[6]) const override {
    if (out != nullptr) {
      std::memcpy(out, mac_, 6);
    }
  }

  [[nodiscard]] KStatus transmit(std::span<const uint8_t>) override {
    return kerr(KError::Notsup);
  }

 private:
  char name_[16]{};
  uint8_t mac_[6]{};
};

void nic_shutdown_hook(ServiceEndpoint* ep) {
  service_peer_offline(*ep);
  if (!ep->nic_deactivate()) {
    return;
  }
  char name[16]{};
  std::memcpy(name, ep->nic_name(), sizeof(name));
  NetRegistry::remove(name);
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
  const bool wifi = service_wifi_slot(ep.instance());
  if (wifi ? req.kind != DAVEOS_NIC_KIND_CYW43455
           : (req.kind != DAVEOS_NIC_KIND_VIRTIO && req.kind != DAVEOS_NIC_KIND_GENET)) {
    return kerr(KError::Inval);
  }
  if (req.mtu > 1500) {
    return kerr(KError::Inval);
  }
  char name[16]{};
  std::memcpy(name, req.name, sizeof(name));
  if (!valid_name(name) ||
      (DAVEOS_SERVICE_WIFI && wifi != (std::strcmp(name, "wlan0") == 0))) {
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
      ServiceNetDevice(name, req.mac);
  if (dev == nullptr) {
    return kerr(KError::Nomem);
  }
  std::unique_ptr<NetDevice> holder(dev);
  if (auto st = NetRegistry::add(std::move(holder)); !st) {
    return st;
  }
  /* Last: from here a shutdown undoes the registration. */
  ep.set_nic_shutdown_hook(&nic_shutdown_hook);
  if (!ep.nic_activate(name, req.kind)) {
    NetRegistry::remove(name);
    return kerr(KError::Busy);
  }
  service_net_direct(name, ep.generation());
  service_peer_online(ep);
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
  const bool is_virtio_dma =
      ep.service_class() == DAVEOS_SERVICE_CLASS_VIRTIO_BLK ||
      ep.service_class() == DAVEOS_SERVICE_CLASS_VIRTIO_INPUT ||
      ep.service_class() == DAVEOS_SERVICE_CLASS_VIRTIO_SND;
  if ((!ep.is_nic() && !is_virtio_dma) || ep.dead()) {
    return kerr(KError::Io);
  }
  if (req.src_kind != DAVEOS_NIC_ADDR_SRC_DMA) {
    return kerr(KError::Inval);
  }
  auto source = ep.grants().dma_pa(req.src_id, req.src_off);
  if (!source) return kerr(source.error());
  const uintptr_t addr = *source;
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
