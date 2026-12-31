#include "dev/hw_grant.h"

#include "board.h"
#include "eventfd.h"
#include "intc.h"
#include "irq_registry.h"
#include "pmm.h"
#include "process.h"
#include "vmm.h"

#include <cstring>
#include <new>

namespace {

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

HwGrantSet::~HwGrantSet() { revoke(); }

bool HwGrantSet::matches_slot(uint32_t grant_id) const {
  if (!manifest_.virtio_id) return true;
  if (grant_id >= manifest_.mmio_count) return false;
  const auto& grant = manifest_.mmio[grant_id];
  if (grant.size < 12) return false;
  auto* id = reinterpret_cast<volatile uint32_t*>(phys_to_virt(grant.phys_base + 8));
  return *id == manifest_.virtio_id;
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
  uintptr_t va = find_free_va(proc->as, grant.size);
  if (va == 0) {
    return kerr(KError::Nomem);
  }
  const unsigned prot = grant.readonly ? VMM_PAGE_R_EL0 : VMM_PAGE_RW_EL0;
  for (size_t off = 0; off < grant.size; off += PAGE_SIZE) {
    if (auto st = proc->as.map_page(va + off, grant.phys_base + off, prot,
                                    VMM_MARK_DEVICE);
        !st) {
      for (size_t undo = 0; undo < off; undo += PAGE_SIZE) {
        proc->as.unmap_page(va + undo);
      }
      return st;
    }
  }
  slot->active = true;
  slot->grant_id = grant_id;
  slot->proc = proc;
  slot->va = va;
  slot->size = grant.size;
  out->grant_id = grant_id;
  out->flags = 0;
  out->va = va;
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
  const bool probe = !req->is_write && w == 4 && req->offset <= 8;
  if ((!probe && !matches_slot(req->grant_id)) || (req->is_write && grant.readonly)) {
    return kerr(KError::Perm);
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

KResult<int> HwGrantSet::attach_irq(uint32_t grant_id) {
  Process* proc = Process::current;
  if (proc == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  MutexGuard g(lock_);
  if (revoked_) {
    return kerr_t<int>(KError::Io);
  }
  if (grant_id >= manifest_.irq_count) {
    return kerr_t<int>(KError::Inval);
  }
  if (!matches_slot(grant_id)) return kerr_t<int>(KError::Perm);
  const uint32_t irq = manifest_.irqs[grant_id].irq;
  AttachedIrq* slot = nullptr;
  for (AttachedIrq& s : irqs_) {
    if (s.active && s.grant_id == grant_id) {
      return kerr_t<int>(KError::Busy);
    }
    if (!s.active && slot == nullptr) {
      slot = &s;
    }
  }
  if (slot == nullptr) {
    return kerr_t<int>(KError::Nomem);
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

  slot->active = true;
  slot->masked = false;
  slot->grant_id = grant_id;
  slot->irq = irq;
  slot->efd_file = std::move(file);
  if (auto st = IrqRegistry::register_irq(irq, &HwGrantSet::irq_trampoline,
                                          slot, "service-irq");
      !st) {
    slot->active = false;
    slot->efd_file = {};
    (void)proc->fds.close(*fd);
    return kerr_t<int>(st.error());
  }
  Intc::enable_irq(irq);
  return *fd;
}

KStatus HwGrantSet::ack_irq(uint32_t grant_id) {
  MutexGuard g(lock_);
  if (revoked_) {
    return kerr(KError::Io);
  }
  for (AttachedIrq& s : irqs_) {
    if (s.active && s.grant_id == grant_id) {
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
  uintptr_t va = find_free_va(proc->as, req->size);
  if (va == 0) {
    for (size_t i = 0; i < pages; i++) {
      pmm.unref(static_cast<uint8_t*>(*mem) + i * PAGE_SIZE);
    }
    return kerr(KError::Nomem);
  }
  for (size_t i = 0; i < pages; i++) {
    /* Kernel holds its own reference; user mapping takes a second one. */
    pmm.ref(static_cast<uint8_t*>(*mem) + i * PAGE_SIZE);
    if (auto st = proc->as.map_page(va + i * PAGE_SIZE, pa + i * PAGE_SIZE,
                                    VMM_PAGE_RW_EL0,
                                    VMM_MARK_SHARED | VMM_MARK_LOCKED);
        !st) {
      pmm.unref(static_cast<uint8_t*>(*mem) + i * PAGE_SIZE);
      for (size_t j = 0; j < i; j++) {
        proc->as.unmap_page(va + j * PAGE_SIZE);
      }
      for (size_t j = 0; j < pages; j++) {
        pmm.unref(static_cast<uint8_t*>(*mem) + j * PAGE_SIZE);
      }
      return st;
    }
  }
  slot->active = true;
  slot->handle = next_dma_handle_++;
  slot->direction = req->direction;
  slot->proc = proc;
  slot->va = va;
  slot->pa = pa;
  slot->size = req->size;
  req->handle = slot->handle;
  req->reserved = 0;
  req->va = va;
  return kok();
}

void HwGrantSet::release_dma_locked(DmaBuf& d, bool quiesced) {
  if (d.proc != nullptr && d.proc->state == PROC_LIVE) {
    for (size_t off = 0; off < d.size; off += PAGE_SIZE) {
      d.proc->as.unmap_page(d.va + off);
    }
  }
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
  d.proc = nullptr;
  d.va = 0;
  d.pa = 0;
  d.size = 0;
}

KStatus HwGrantSet::free_dma(const DaveosServiceDmaFree& req) {
  MutexGuard g(lock_);
  for (DmaBuf& d : dma_) {
    if (d.active && d.handle == req.handle) {
      release_dma_locked(d, req.quiesced != 0);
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

bool HwGrantSet::revoke() {
  MutexGuard g(lock_);
  if (revoked_) {
    return quiesced_;
  }
  revoked_ = true;
  if (pinmux_mask_ != 0) {
    hw_pinmux_release(pinmux_mask_);
    pinmux_mask_ = 0;
  }
  /* 1. Mask and unregister all IRQs first. */
  for (AttachedIrq& s : irqs_) {
    if (s.active) {
      Intc::disable_irq(s.irq);
      IrqRegistry::unregister_irq(s.irq);
      s.active = false;
      s.masked = false;
      s.efd_file = {};
    }
  }
  /* 2. Revoke all MMIO mappings (unmap + TLB invalidate). */
  for (MappedMmio& m : mmio_) {
    if (m.active) {
      if (m.proc != nullptr && m.proc->state == PROC_LIVE) {
        for (size_t off = 0; off < m.size; off += PAGE_SIZE) {
          m.proc->as.unmap_page(m.va + off);
        }
      }
      m.active = false;
      m.proc = nullptr;
    }
  }
  /* 3. The driver can no longer reach the device, so what is stopped here
   * stays stopped. A device that was never written has no DMA to stop. */
  const bool stopped = manifest_.quiesce != nullptr &&
                       (written_ == 0 || manifest_.quiesce(written_));
  quiesced_ = stopped || written_ == 0;
  /* 4. Unmap the DMA buffers still active, and quarantine them unless the
   * device is known to have stopped. */
  for (DmaBuf& d : dma_) {
    if (d.active) {
      release_dma_locked(d, stopped);
    }
  }
  return quiesced_;
}
