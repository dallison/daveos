#include "dev/hw_grant.h"

#include "board.h"
#include "eventfd.h"
#include "intc.h"
#include "irq_registry.h"
#include "pgtable.h"
#include "pmm.h"
#include "process.h"
#include "vmm.h"

#include <cstring>
#include <new>

namespace {

bool virtio_matches(const HwMmioGrant& grant, uint32_t device) {
  if (grant.size < 12) return false;
  auto* id = reinterpret_cast<volatile uint32_t*>(phys_to_virt(grant.phys_base + 8));
  return *id == device;
}

uintptr_t find_free_va(AddrSpace& as, size_t size) {
  uintptr_t hint = USER_MMAP_BASE;
  while (hint + size <= USER_STACK_LIMIT) {
    uintptr_t va = as.find_hole(hint, USER_STACK_LIMIT, size);
    if (va == 0) {
      return 0;
    }
    bool clash = false;
    for (size_t off = 0; off < size; off += PAGE_SIZE) {
      if (as.mapped(va + off)) {
        hint = va + off + PAGE_SIZE;
        clash = true;
        break;
      }
    }
    if (!clash) {
      return va;
    }
  }
  return 0;
}

}  // namespace

KResult<uintptr_t> HwMapping::map(AddrSpace& owner, uintptr_t pa, size_t size,
                                  bool device, bool readonly) {
  if (!size || ((pa | size) & (PAGE_SIZE - 1u)) ||
      size > USER_STACK_LIMIT - USER_MMAP_BASE || pa > UINTPTR_MAX - size)
    return kerr_t<uintptr_t>(KError::Inval);
  const uintptr_t va = find_free_va(owner, size);
  if (!va) return kerr_t<uintptr_t>(KError::Nomem);
  const unsigned prot = readonly ? VMM_PAGE_R_EL0 : VMM_PAGE_RW_EL0;
  const unsigned marks = device ? VMM_MARK_DEVICE
                                : VMM_MARK_SHARED | VMM_MARK_LOCKED;
  for (size_t off = 0; off < size; off += PAGE_SIZE) {
    auto* frame = reinterpret_cast<void*>(phys_to_virt(pa + off));
    if (!device) pmm.ref(frame);
    if (auto st = owner.map_page(va + off, pa + off, prot, marks); !st) {
      if (!device) pmm.unref(frame);
      owner.unmap_range(va, off);
      return kerr_t<uintptr_t>(st.error());
    }
  }
  // mmap's hole search uses VMAs, not PTEs. Drivers can attach new
  // Subspace channels after the hardware has already been mapped.
  if (auto st = owner.note_vma(va, va + size, prot, true); !st) {
    owner.unmap_range(va, size);
    return kerr_t<uintptr_t>(st.error());
  }
  return va;
}

void HwMapping::unmap(AddrSpace& owner, uintptr_t va, uintptr_t pa, size_t size,
                      bool device) {
  // A driver may have unmapped and reused part of the original VA range.
  for (size_t off = 0; off < size; off += PAGE_SIZE) {
    Pgtable::Leaf leaf;
    if (!Pgtable::lookup(owner.root, va + off, &leaf) ||
        leaf.device != device || leaf.pa != pa + off) continue;
    owner.forget_vma(va + off, va + off + PAGE_SIZE);
    owner.unmap_page(va + off);
  }
}

HwGrantSet::~HwGrantSet() { revoke(); }

bool HwGrantManifest::select_virtio(uint32_t instance) {
  // QEMU populates virtio-mmio slots from high to low. Keep physical grant
  // indices intact: revoke() uses those very bits to reset written devices.
  for (size_t i = mmio_count; i > 0; --i) {
    if (!virtio_matches(mmio[i - 1], virtio_id)) continue;
    if (instance == 0) {
      virtio_slot = static_cast<int>(i - 1);
      return true;
    }
    --instance;
  }
  return false;
}

bool HwGrantSet::matches_slot(uint32_t grant_id) const {
  if (!manifest_.virtio_id) return true;
  if (grant_id >= manifest_.mmio_count) return false;
  if (manifest_.virtio_slot >= 0 &&
      grant_id != static_cast<uint32_t>(manifest_.virtio_slot)) return false;
  return virtio_matches(manifest_.mmio[grant_id], manifest_.virtio_id);
}

KStatus HwGrantSet::map_mmio(uint32_t grant_id, DaveosServiceMmioMap* out) {
  Process* proc = Process::current;
  if (proc == nullptr || proc->state != PROC_LIVE || out == nullptr) {
    return kerr(KError::Inval);
  }
  MutexGuard g(lock_);
  if (revoked_) {
    return kerr(KError::Io);
  }
  if (grant_id >= manifest_.mmio_count) {
    return kerr(KError::Inval);
  }
  const HwMmioGrant& grant = manifest_.mmio[grant_id];
  if (!grant.mappable || !matches_slot(grant_id) || grant.size == 0 ||
      (grant.phys_base & (PAGE_SIZE - 1u)) != 0 ||
      (grant.size & (PAGE_SIZE - 1u)) != 0) {
    return kerr(KError::Perm);
  }
  MappedMmio* slot = nullptr;
  for (MappedMmio& m : mmio_) {
    if (m.active && m.grant_id == grant_id) {
      return kerr(KError::Busy);
    }
    if (!m.active && slot == nullptr) {
      slot = &m;
    }
  }
  if (slot == nullptr) {
    return kerr(KError::Nomem);
  }
  auto va = HwMapping::map(proc->as, grant.phys_base, grant.size,
                           /*device=*/true, grant.readonly);
  if (!va) return kerr(va.error());
  slot->active = true;
  slot->grant_id = grant_id;
  slot->owner.share_from(proc->as);
  slot->va = *va;
  slot->size = grant.size;
  out->grant_id = grant_id;
  out->flags = 0;
  out->va = *va;
  out->size = grant.size;
  return kok();
}

KStatus HwGrantSet::mmio_rw(DaveosServiceMmioRw* req) {
  if (req == nullptr) {
    return kerr(KError::Inval);
  }
  MutexGuard g(lock_);
  if (revoked_) {
    return kerr(KError::Io);
  }
  if (req->grant_id >= manifest_.mmio_count) {
    return kerr(KError::Inval);
  }
  const HwMmioGrant& grant = manifest_.mmio[req->grant_id];
  const uint32_t w = req->width;
  if (w != 1u && w != 2u && w != 4u && w != 8u) {
    return kerr(KError::Inval);
  }
  if ((req->offset & (w - 1u)) != 0 || req->offset > grant.size ||
      w > grant.size - req->offset) {
    return kerr(KError::Inval);
  }
  // Drivers may probe the three read-only identification registers.
  const bool probe = manifest_.virtio_slot < 0 && !req->is_write && w == 4 && req->offset <= 8;
  if ((!probe && !matches_slot(req->grant_id)) || (req->is_write && grant.readonly)) {
    return kerr(KError::Perm);
  }
  // A selected virtio NIC and virtio_net.ko claim the same per-slot IRQ.
  // Claim at probe, before either driver can reset a competing owner's queues.
  if (manifest_.virtio_slot >= 0 && !written_) {
    if (req->grant_id >= manifest_.irq_count) return kerr(KError::Inval);
    auto claim = reserve_irq_locked(req->grant_id, manifest_.irqs[req->grant_id].irq);
    if (!claim) return kerr(claim.error());
  }
  const uintptr_t addr = phys_to_virt(grant.phys_base + req->offset);
  if (req->is_write != 0) {
    written_ |= 1u << (req->grant_id % 32u);
    switch (w) {
      case 1:
        *reinterpret_cast<volatile uint8_t*>(addr) =
            static_cast<uint8_t>(req->value);
        break;
      case 2:
        *reinterpret_cast<volatile uint16_t*>(addr) =
            static_cast<uint16_t>(req->value);
        break;
      case 4:
        *reinterpret_cast<volatile uint32_t*>(addr) =
            static_cast<uint32_t>(req->value);
        break;
      case 8:
        *reinterpret_cast<volatile uint64_t*>(addr) = req->value;
        break;
    }
  } else {
    switch (w) {
      case 1:
        req->value = *reinterpret_cast<volatile uint8_t*>(addr);
        break;
      case 2:
        req->value = *reinterpret_cast<volatile uint16_t*>(addr);
        break;
      case 4:
        req->value = *reinterpret_cast<volatile uint32_t*>(addr);
        break;
      case 8:
        req->value = *reinterpret_cast<volatile uint64_t*>(addr);
        break;
    }
  }
  return kok();
}

void HwGrantSet::irq_trampoline(void* ctx) {
  auto* slot = static_cast<AttachedIrq*>(ctx);
  /* Mask immediately so level-triggered IRQs do not storm before the driver
   * runs. The driver rearms via IRQ_ACK. */
  Intc::disable_irq(slot->irq);
  slot->masked = true;
  if (slot->efd_file) {
    if (Device* d = slot->efd_file->device()) {
      if (EventFd* e = d->as_eventfd()) {
        (void)e->try_add(1);
      }
    }
  }
}

KResult<HwGrantSet::AttachedIrq*> HwGrantSet::reserve_irq_locked(uint32_t grant_id,
                                                               uint32_t irq) {
  AttachedIrq* slot = nullptr;
  for (AttachedIrq& s : irqs_) {
    if (s.active && s.grant_id == grant_id) return &s;
    if (!s.active && slot == nullptr) {
      slot = &s;
    }
  }
  if (!slot) return kerr_t<AttachedIrq*>(KError::Nomem);
  slot->grant_id = grant_id;
  slot->irq = irq;
  if (auto st = IrqRegistry::register_irq(slot->irq, &HwGrantSet::irq_trampoline,
                                          slot, "service-irq"); !st) {
    return kerr_t<AttachedIrq*>(st.error());
  }
  Intc::disable_irq(slot->irq);
  slot->active = true;
  return slot;
}

KResult<int> HwGrantSet::attach_irq(uint32_t grant_id) {
  MutexGuard g(lock_);
  if (revoked_) {
    return kerr_t<int>(KError::Io);
  }
  if (grant_id >= manifest_.irq_count) return kerr_t<int>(KError::Inval);
  if (!matches_slot(grant_id)) return kerr_t<int>(KError::Perm);
  return attach_irq_locked(grant_id, manifest_.irqs[grant_id].irq);
}

KResult<int> HwGrantSet::attach_pci_irq(uint32_t irq, bool polling) {
  MutexGuard g(lock_);
  if (revoked_) return kerr_t<int>(KError::Io);
  if (!irq || manifest_.irq_count) return kerr_t<int>(KError::Inval);
  if (!polling) return attach_irq_locked(0, irq);
  auto claim = reserve_irq_locked(0, irq);
  if (!claim) return kerr_t<int>(claim.error());
  return -1;
}

KResult<int> HwGrantSet::attach_irq_locked(uint32_t grant_id, uint32_t irq) {
  Process* proc = Process::current;
  if (!proc) return kerr_t<int>(KError::Inval);
  for (const auto& s : irqs_) {
    if (s.active && s.grant_id == grant_id && s.efd_file)
      return kerr_t<int>(KError::Busy);
  }
  auto efd = EventFd::create(0, 0);
  if (!efd) {
    return kerr_t<int>(KError::Nomem);
  }
  auto file = File::open_eventfd(std::move(efd));
  if (!file) {
    return kerr_t<int>(KError::Nomem);
  }
  auto fd = proc->fds.share_file(file.get(), /*cloexec=*/true);
  if (!fd) {
    return kerr_t<int>(fd.error());
  }

  auto claim = reserve_irq_locked(grant_id, irq);
  if (!claim) {
    (void)proc->fds.close(*fd);
    return kerr_t<int>(claim.error());
  }
  auto* slot = *claim;
  slot->masked = false;
  slot->efd_file = std::move(file);
  Intc::enable_irq(slot->irq);
  return *fd;
}

KStatus HwGrantSet::ack_irq(uint32_t grant_id) {
  MutexGuard g(lock_);
  if (revoked_) {
    return kerr(KError::Io);
  }
  for (AttachedIrq& s : irqs_) {
    if (s.active && s.grant_id == grant_id && s.efd_file) {
      if (s.masked) {
        s.masked = false;
        Intc::enable_irq(s.irq);
      }
      return kok();
    }
  }
  return kerr(KError::Inval);
}

KStatus HwGrantSet::alloc_dma(DaveosServiceDmaAlloc* req) {
  Process* proc = Process::current;
  if (proc == nullptr || proc->state != PROC_LIVE || req == nullptr) {
    return kerr(KError::Inval);
  }
  if (req->size == 0 || req->size > kMaxDmaSize ||
      (req->size & (PAGE_SIZE - 1u)) != 0 ||
      req->direction < DAVEOS_SERVICE_DMA_TO_DEVICE ||
      req->direction > DAVEOS_SERVICE_DMA_BIDIR) {
    return kerr(KError::Inval);
  }
  MutexGuard g(lock_);
  if (revoked_) {
    return kerr(KError::Io);
  }
  if (!manifest_.allow_dma) {
    return kerr(KError::Perm);
  }
  DmaBuf* slot = nullptr;
  for (DmaBuf& d : dma_) {
    if (!d.active) {
      slot = &d;
      break;
    }
  }
  if (slot == nullptr) {
    return kerr(KError::Nomem);
  }
  const size_t pages = req->size / PAGE_SIZE;
  auto mem = pages == 1 ? pmm.alloc(PageUse::Kernel, /*zero=*/true)
                        : pmm.alloc_contiguous(pages, PageUse::Kernel);
  if (!mem) {
    return kerr(KError::Nomem);
  }
  if (pages > 1) {
    std::memset(*mem, 0, req->size);
  }
  const uintptr_t pa = virt_to_phys(reinterpret_cast<uintptr_t>(*mem));
  auto va = HwMapping::map(proc->as, pa, req->size, /*device=*/false);
  if (!va) {
    for (size_t i = 0; i < pages; i++) {
      pmm.unref(static_cast<uint8_t*>(*mem) + i * PAGE_SIZE);
    }
    return kerr(va.error());
  }
  slot->active = true;
  slot->handle = next_dma_handle_++;
  slot->direction = req->direction;
  slot->owner.share_from(proc->as);
  slot->va = *va;
  slot->pa = pa;
  slot->size = req->size;
  req->handle = slot->handle;
  req->reserved = 0;
  req->va = *va;
  return kok();
}

void HwGrantSet::release_dma_locked(DmaBuf& d, bool quiesced) {
  HwMapping::unmap(d.owner, d.va, d.pa, d.size, /*device=*/false);
  d.owner.destroy();
  const size_t pages = d.size / PAGE_SIZE;
  if (quiesced) {
    auto* kva = reinterpret_cast<uint8_t*>(phys_to_virt(d.pa));
    for (size_t i = 0; i < pages; i++) {
      pmm.unref(kva + i * PAGE_SIZE);
    }
  } else {
    /* Quiescence could not be confirmed: quarantine the pages (keep them
     * pinned out of PMM) so in-flight hardware DMA cannot corrupt future
     * allocations. */
    quarantined_pages_ += pages;
  }
  d.active = false;
  d.va = 0;
  d.pa = 0;
  d.size = 0;
}

KStatus HwGrantSet::free_dma(const DaveosServiceDmaFree& req) {
  MutexGuard g(lock_);
  if (!manifest_.allow_dma) return kerr(KError::Perm);
  for (DmaBuf& d : dma_) {
    if (d.active && d.handle == req.handle) {
      /* Do not trust a userland driver's quiesced claim: quarantine until
       * revoke() confirms the device is reset. */
      release_dma_locked(d, /*quiesced=*/false);
      return kok();
    }
  }
  return kerr(KError::Inval);
}

KStatus HwGrantSet::dma_write_u64(uint32_t handle, size_t off,
                                  uint64_t value) {
  MutexGuard g(lock_);
  if (revoked_) {
    return kerr(KError::Io);
  }
  for (DmaBuf& d : dma_) {
    if (d.active && d.handle == handle) {
      if (off % 8 != 0 || off > d.size || d.size - off < 8) {
        return kerr(KError::Inval);
      }
      auto* dst = reinterpret_cast<uint64_t*>(phys_to_virt(d.pa + off));
      *dst = value;
      return kok();
    }
  }
  return kerr(KError::Inval);
}

KResult<uintptr_t> HwGrantSet::dma_pa(uint32_t handle, size_t off) {
  MutexGuard g(lock_);
  if (revoked_) {
    return kerr_t<uintptr_t>(KError::Io);
  }
  for (DmaBuf& d : dma_) {
    if (d.active && d.handle == handle) {
      if (off >= d.size) {
        return kerr_t<uintptr_t>(KError::Inval);
      }
      return d.pa + off;
    }
  }
  return kerr_t<uintptr_t>(KError::Inval);
}

KStatus HwGrantSet::claim_pinmux(uint64_t mask) {
  MutexGuard g(lock_);
  if (revoked_) {
    return kerr(KError::Io);
  }
  if (auto st = hw_pinmux_claim(mask); !st) {
    return st;
  }
  pinmux_mask_ |= mask;
  return kok();
}

bool HwGrantSet::revoke(bool (*stop_pci)()) {
  MutexGuard g(lock_);
  if (revoked_) {
    return quiesced_;
  }
  revoked_ = true;
  if (pinmux_mask_ != 0) {
    hw_pinmux_release(pinmux_mask_);
    pinmux_mask_ = 0;
  }
  /* 1. Mask IRQs, retaining ownership through the hardware reset. */
  for (AttachedIrq& s : irqs_) {
    if (s.active) Intc::disable_irq(s.irq);
  }
  /* 2. Revoke all MMIO mappings (unmap + TLB invalidate). */
  for (MappedMmio& m : mmio_) {
    if (m.active) {
      HwMapping::unmap(m.owner, m.va, manifest_.mmio[m.grant_id].phys_base,
                       m.size, /*device=*/true);
      m.owner.destroy();
      m.active = false;
    }
  }
  /* 3. The driver can no longer reach the device, so what is stopped here
   * stays stopped. A device that was never written has no DMA to stop. */
  const bool stopped = stop_pci ? stop_pci()
                                : manifest_.quiesce != nullptr &&
                                      (written_ == 0 || manifest_.quiesce(written_));
  quiesced_ = stopped || (!stop_pci && written_ == 0);
  for (AttachedIrq& s : irqs_) {
    if (!s.active) continue;
    IrqRegistry::unregister_irq(s.irq);
    s.active = false;
    s.masked = false;
    s.efd_file = {};
  }
  /* 4. Unmap the DMA buffers still active, and quarantine them unless the
   * device is known to have stopped. */
  for (DmaBuf& d : dma_) {
    if (d.active) {
      release_dma_locked(d, stopped);
    }
  }
  return quiesced_;
}
