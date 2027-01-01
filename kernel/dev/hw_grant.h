#pragma once

/*
 * Board-authorized hardware grants for userspace driver services (Phase C).
 *
 * Each service class has a static list of allowed MMIO regions and IRQs.
 * Full-page dedicated MMIO regions can be mapped as Device-nGnRnE pages and
 * revoked (unmapped + TLB-invalidated) on endpoint shutdown. Sub-page regions
 * (such as QEMU virtio-mmio's 0x200-byte slots) are never mapped raw and are
 * instead accessed through kernel-mediated register read/write.
 *
 * IRQs are masked in interrupt context (Intc::disable_irq) and delivered via
 * an EventFd; the driver explicitly rearms them via IRQ_ACK.
 *
 * DMA buffers are kernel-allocated and kernel-owned; the driver receives an
 * opaque handle and a user VA, never a physical address. If a buffer is
 * released without confirmed device quiescence, its pages are quarantined.
 */

#include "dev/pinmux.h"
#include "file.h"
#include "kresult.h"
#include "mutex.h"
#include "service_protocol.h"
#include "vmm.h"

#include <stddef.h>
#include <stdint.h>
#include <span>

struct HwMmioGrant {
  uintptr_t phys_base;
  size_t size;
  bool mappable; /* true only for dedicated, page-aligned regions */
  bool readonly;
};

struct HwIrqGrant {
  uint32_t irq; /* GIC INTID */
};

struct HwGrantManifest {
  const HwMmioGrant* mmio = nullptr;
  size_t mmio_count = 0;
  const HwIrqGrant* irqs = nullptr;
  size_t irq_count = 0;
  bool allow_dma = false;
  /* Stop DMA on the devices behind |written|, a bit per MMIO grant the driver
   * wrote. True once they can no longer touch memory. Null when the class has
   * no way to stop its device. Called with the driver already locked out. */
  bool (*quiesce)(uint32_t written) = nullptr;
  // Nonzero restricts mediated registers and IRQs to matching virtio slots.
  uint32_t virtio_id = 0;
  int virtio_slot = -1;  // If selected, even identification reads are scoped.
  [[nodiscard]] bool select_virtio(uint32_t instance);
};

/* Pinmux ownership coordination lives in dev/pinmux.h (always built). */

// Shared by static grants and PCI brokers. The broker pins the address space
// and keeps a separate PMM reference on DMA pages until hardware shutdown.
namespace HwMapping {
[[nodiscard]] KResult<uintptr_t> map(AddrSpace& owner, uintptr_t pa, size_t size,
                                     bool device, bool readonly = false);
void unmap(AddrSpace& owner, uintptr_t va, uintptr_t pa, size_t size, bool device);
}  // namespace HwMapping

/* Runtime hardware grants owned by one ServiceEndpoint. */
class HwGrantSet {
 public:
  static constexpr size_t kMaxMappedMmio = 4;
  static constexpr size_t kMaxIrqs = 4;
  static constexpr size_t kMaxDma = 16;
  static constexpr size_t kMaxDmaSize = 65536;

  explicit HwGrantSet(const HwGrantManifest& manifest) : manifest_(manifest) {}
  ~HwGrantSet();
  HwGrantSet(const HwGrantSet&) = delete;
  HwGrantSet& operator=(const HwGrantSet&) = delete;

  [[nodiscard]] KStatus map_mmio(uint32_t grant_id, DaveosServiceMmioMap* out);
  [[nodiscard]] KStatus mmio_rw(DaveosServiceMmioRw* req);
  [[nodiscard]] KResult<int> attach_irq(uint32_t grant_id);
  // Kernel-selected INTx only. Never add it to the user-selectable manifest.
  // Polling reserves the line masked, with no eventfd or ACK capability.
  [[nodiscard]] KResult<int> attach_pci_irq(uint32_t irq, bool polling);
  [[nodiscard]] KStatus ack_irq(uint32_t grant_id);
  [[nodiscard]] KStatus alloc_dma(DaveosServiceDmaAlloc* req);
  [[nodiscard]] KStatus free_dma(const DaveosServiceDmaFree& req);
  /* For NIC_DMA_ADDR: the PA of a live DMA buffer plus |off|, and a store
   * of a u64 into one. */
  [[nodiscard]] KResult<uintptr_t> dma_pa(uint32_t handle, size_t off);
  [[nodiscard]] KStatus dma_write_u64(uint32_t handle, size_t off,
                                        uint64_t value);
  /* Claim GPIO pins in the pinmux registry until revoke(). Busy when any
   * pin is already reserved or claimed by someone else. */
  [[nodiscard]] KStatus claim_pinmux(uint64_t mask);

  /* Lock the driver out, stop its device, and free the DMA pages, or
   * quarantine them if the device did not stop. Safe to call more than once.
   * False when a device the driver programmed may still be doing DMA.
   * A PCI broker revokes its own mappings and stops DMA under the IRQ lock,
   * between masking and unregistering the line, including on startup failure. */
  bool revoke(bool (*stop_pci)() = nullptr);

  [[nodiscard]] uint64_t quarantined_pages() const {
    return quarantined_pages_;
  }

 private:
  /* An inherited endpoint can outlive the process or its original image.
   * Hold the actual address space until the mapping is revoked. */
  struct MappedMmio {
    bool active = false;
    uint32_t grant_id = 0;
    AddrSpace owner;
    uintptr_t va = 0;
    size_t size = 0;
  };

  struct AttachedIrq {
    bool active = false;
    bool masked = false;
    uint32_t grant_id = 0;
    uint32_t irq = 0;
    KRefPtr<File> efd_file;
  };

  struct DmaBuf {
    bool active = false;
    uint32_t handle = 0;
    uint32_t direction = 0;
    AddrSpace owner;
    uintptr_t va = 0;
    uintptr_t pa = 0;
    size_t size = 0;
  };

  static void irq_trampoline(void* ctx);
  [[nodiscard]] KResult<AttachedIrq*> reserve_irq_locked(uint32_t grant_id,
                                                        uint32_t irq);
  [[nodiscard]] KResult<int> attach_irq_locked(uint32_t grant_id, uint32_t irq);
  [[nodiscard]] bool matches_slot(uint32_t grant_id) const;
  void release_dma_locked(DmaBuf& d, bool quiesced);

  Mutex lock_;
  HwGrantManifest manifest_;
  bool revoked_ = false;
  bool quiesced_ = false;
  uint32_t written_ = 0; /* MMIO grants the driver wrote, one bit each */
  uint64_t pinmux_mask_ = 0;
  uint32_t next_dma_handle_ = 1;
  uint64_t quarantined_pages_ = 0;
  MappedMmio mmio_[kMaxMappedMmio]{};
  AttachedIrq irqs_[kMaxIrqs]{};
  DmaBuf dma_[kMaxDma]{};
};
