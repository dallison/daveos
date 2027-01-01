// xhcid programs the controller, but cannot pick a requester, map PCI
// configuration space, enable DMA or declare that a transfer has stopped.
#include "dev/service_xhci.h"

#include "board.h"
#include "cmdline.h"
#include "cpu.h"
#include "dev/hw_grant.h"
#include "dev/pci.h"
#include "pgtable.h"
#include "pmm.h"
#include "process.h"
#include "safety.h"
#include "subspace/service_endpoint.h"
#include "thread.h"
#include "timer.h"
#include "uaccess.h"
#include "xhci_grant.h"
#include "xhci_regs.h"

#include <atomic>
#include <stdio.h>

namespace {

using namespace Xhci::Regs;

// One controller, one generation, one address space. Keep the allocation
// ledger out of generic DMA grants: no handles, FREE or quiesced bit here.
// 512 scratchpads plus rings, contexts, reports and contiguous bulk buffers.
constexpr unsigned kMaxPages = 768;
constexpr unsigned kMaxRun = 16;
struct Run {
  uintptr_t pa;
  uintptr_t va;
  size_t bytes;
};

std::atomic<bool> ready{false};
Mutex lock;
ServiceEndpoint* owner;  // Non-owning; shutdown clears this under lock.
AddrSpace space;
Pci::Dev controller;
Run bar;
Run arena[kMaxPages];
unsigned runs;
unsigned pages;
bool denied;
bool quarantined;

volatile uint8_t* capabilities() {
  return reinterpret_cast<volatile uint8_t*>(phys_to_virt(bar.pa));
}

// A service can die while resetting the controller. Halt xHCI, then reset.
// USBCMD is written first; CNR is checked after HCRST completes.
bool reset_controller() {
  auto* cap = capabilities();
  const unsigned length = *cap;
  if (length < 0x20 || (length & 3) || length + 8 > bar.bytes) {
    printf("xhci: bad CAPLENGTH %u bar=%lx size=%lx\n", length,
           static_cast<unsigned long>(bar.pa),
           static_cast<unsigned long>(bar.bytes));
    return false;
  }
  auto* op = cap + length;
  const uint64_t deadline = timer.monotonic_ns() + 1000000000ull;
  wr32(op, kOpUsbCmd, rd32(op, kOpUsbCmd) & ~(kCmdRun | kCmdIntE));
  while (!(rd32(op, kOpUsbSts) & kStsHch)) {
    if (timer.monotonic_ns() >= deadline) {
      printf("xhci: halt timed out cmd=%x sts=%x\n", rd32(op, kOpUsbCmd),
             rd32(op, kOpUsbSts));
      return false;
    }
  }
  wr32(op, kOpUsbCmd, kCmdHcRst);
  while ((rd32(op, kOpUsbCmd) & kCmdHcRst) || (rd32(op, kOpUsbSts) & kStsCnr)) {
    if (timer.monotonic_ns() >= deadline) {
      printf("xhci: reset timed out cmd=%x sts=%x\n", rd32(op, kOpUsbCmd),
             rd32(op, kOpUsbSts));
      return false;
    }
  }
  return true;
}

// Keep the broker lock out of lazy file faults (which can in turn need a
// driver). Both ioctls exchange small, resident, writable service records.
bool valid_record(uintptr_t arg, size_t size) {
  if (arg < USER_VA_MIN || arg > USER_VA_MAX - size) return false;
  for (uintptr_t va = arg & ~(PAGE_SIZE - 1); va < arg + size; va += PAGE_SIZE) {
    Pgtable::Leaf leaf;
    if (!Pgtable::lookup(Process::current->as.root, va, &leaf) || leaf.device ||
        (!leaf.el0_write && !(leaf.cow && leaf.want_rw))) return false;
  }
  return true;
}

void unmap(const Run& run, bool device) {
  if (run.va) HwMapping::unmap(space, run.va, run.pa, run.bytes, device);
}

// Called by HwGrantSet::revoke with IRQ delivery and ACK both locked out.
bool stop_controller() {
  unmap(bar, /*device=*/true);
  for (unsigned i = 0; i < runs; ++i) unmap(arena[i], /*device=*/false);
  cpu_dma_barrier();
  bool reset = reset_controller();
  // Always attempt cutoff and domain synchronization, even after a timeout.
  const bool detached = pci.disable_bus_master(controller);
  const bool disabled = pci.set_memory_only(controller, false);
  if (Cmdline::has("daveos.test_smmu=quarantine")) {
    printf("xhci: test unconfirmed stop\n");
    reset = false;
  }
  return reset && detached && disabled;
}

// All paths after bus-master enable, including a failed copyout or an
// uncertain SMMU map, come through here. Never release a partially mapped
// run independently: the device could already have fetched its address.
void release_controller() {
  const bool stopped = owner->grants().revoke(stop_controller);
  space.destroy();
  if (stopped) {
    for (unsigned i = 0; i < runs; ++i) {
      const Run& run = arena[i];
      for (size_t off = 0; off < run.bytes; off += PAGE_SIZE)
        pmm.unref(reinterpret_cast<void*>(phys_to_virt(run.pa + off)));
    }
    printf("xhci: revoked controller sid=%u pages=%u\n", controller.requester(), pages);
    runs = pages = 0;
  } else {
    // Keep the PMM pins and ledger for the rest of this boot. Even a new
    // binding or explicit Flight restart cannot re-enable this requester.
    quarantined = true;
    printf("xhci: quarantined controller pages=%u; rebind blocked\n", pages);
  }
  bar = {};
  owner = nullptr;
}

KResult<Run*> allocate(unsigned count) {
  if (!count || count > kMaxRun) return kerr_t<Run*>(KError::Inval);
  if (count > kMaxPages - pages) return kerr_t<Run*>(KError::Nomem);
#ifdef DAVEOS_BOARD_RPI4
  auto mem = pmm.alloc_contiguous_below(count, BOARD_PCIE_DMA_LIMIT, PageUse::Dma);
#else
  auto mem = pmm.alloc_contiguous(count, PageUse::Dma);
#endif
  if (!mem) return kerr_t<Run*>(mem.error());
  const uintptr_t kva = reinterpret_cast<uintptr_t>(*mem);
  Run& run = arena[runs++];
  run = {virt_to_phys(kva), 0, count * PAGE_SIZE};
  pages += count;
  // Drop the allocator's dirty zeroes before publishing to the device.
  // The service maintains its cached DMA buffers at each ownership change.
  cpu_dcache_clean_range(kva, run.bytes);
  cpu_dcache_invalidate_range(kva, run.bytes);
  cpu_dma_barrier();
  return &run;
}

#ifndef DAVEOS_BOARD_RPI4
// Disposable SMMUv3 test boot. Writing ERSTBA makes QEMU actually fetch
// the segment table. Leave this zero page out of the domain, keep it pinned
// until teardown, and never expose BAR0 or run with this configuration.
KStatus deny_erst() {
  auto* cap = capabilities();
  const unsigned runtime = rd32(cap, kCapRtsoff) & ~0x1fu;
  if (!runtime || runtime > bar.bytes - kIr0 - 32) return kerr(KError::Io);
  auto scratch = allocate(1);
  if (!scratch) return kerr(scratch.error());
  const uintptr_t iova = (*scratch)->pa;
  printf("xhci: test denied ERST sid=%u iova=%lx\n", controller.requester(),
         static_cast<unsigned long>(iova));
  wr32(cap + runtime, kIr0 + kIrErstSz, 1);
  wr64(cap + runtime, kIr0 + kIrErstBa, iova);
  cpu_dma_barrier();
  denied = true;
  return kerr(KError::Perm);
}
#endif

KStatus publish_claim(ServiceEndpoint& ep, int irq_fd, uintptr_t arg) {
#ifndef DAVEOS_BOARD_RPI4
  if (Cmdline::has("daveos.test_smmu=deny-erst") &&
      Cmdline::has("daveos.iommu=smmuv3")) return deny_erst();
#endif
  auto va = HwMapping::map(space, bar.pa, bar.bytes, /*device=*/true);
  if (!va) return kerr(va.error());
  bar.va = *va;
  const DaveosXhciClaim claim{bar.va, bar.bytes, irq_fd, kSafetyBuild};
  if (!valid_record(arg, sizeof(claim)) ||
      !UAccess::copyout(arg, &claim, sizeof(claim))) return kerr(KError::Fault);
  if (ep.dead()) return kerr(KError::Io);
  printf("xhci: granted controller sid=%u generation=%llu\n", controller.requester(),
         static_cast<unsigned long long>(ep.generation()));
  return kok();
}

KStatus deny_master() {
  if (!denied) printf("xhci: PCI bus mastering denied\n");
  denied = true;
  return kerr(KError::Perm);
}

KStatus claim_controller(ServiceEndpoint& ep, uintptr_t arg) {
  if (!ready.load(std::memory_order_acquire)) return kerr(KError::Again);
  if (quarantined) {
    printf("xhci: rebind denied (controller quarantined)\n");
    return kerr(KError::Perm);
  }
  if (owner) return kerr(KError::Busy);
  // In particular, do not bring up the Pi root complex on safety boots.
  if (denied || !safety_dma_allowed()) return deny_master();
  if (!pci.find_class(0x0c, 0x03, 0x30, &controller)) return kerr(KError::Nxio);
  const unsigned irq = pci.intx_irq(controller);
  if (!irq) return kerr(KError::Io);
  if (!pci.set_memory_only(controller, false)) return deny_master();
  if (!pci.load_vl805_firmware(controller)) return kerr(KError::Io);
  uint64_t phys = 0, size = 0;
  if (!pci.memory_bar(controller, 0, &phys, &size) || size < PAGE_SIZE ||
      size > 0x100000 || ((phys | size) & (PAGE_SIZE - 1)))
    return kerr(KError::Io);
  bar = {phys, 0, size};
  // VL805 HCRST stays set while PCI bus mastering is off. Attach the DMA
  // domain, enable mastering, then reset so firmware rings cannot run.
  if (!pci.enable_memory_and_bus_master(controller)) {
    (void)pci.set_memory_only(controller, false);
    return deny_master();
  }
  if (!reset_controller()) {
    (void)pci.disable_bus_master(controller);
    (void)pci.set_memory_only(controller, false);
    quarantined = true;
    printf("xhci: initial reset failed; rebind blocked\n");
    return kerr(KError::Perm);
  }
  if (ep.dead() || !valid_record(arg, sizeof(DaveosXhciClaim))) {
    (void)pci.disable_bus_master(controller);
    if (!pci.set_memory_only(controller, false)) return deny_master();
    return kerr(ep.dead() ? KError::Io : KError::Fault);
  }
#ifdef DAVEOS_BOARD_RPI4
  constexpr bool polling = true;
#else
  constexpr bool polling = false;
#endif
  auto fd = ep.grants().attach_pci_irq(irq, polling);
  if (!fd) {
    (void)pci.disable_bus_master(controller);
    if (!pci.set_memory_only(controller, false)) return deny_master();
    return kerr(fd.error());
  }
  auto irq_file = Process::current->fds.file_ref(*fd);
  owner = &ep;
  space.share_from(Process::current->as);
  KStatus st = publish_claim(ep, *fd, arg);
  if (!st) release_controller();
  if (!st && irq_file && Process::current->fds.file(*fd) == irq_file.get())
    (void)Process::current->fds.close(*fd);
  return st;
}

KStatus grant_dma(ServiceEndpoint& ep, uintptr_t arg) {
  if (owner != &ep || space.root != Process::current->as.root)
    return kerr(KError::Perm);
  DaveosXhciDma req{};
  if (!valid_record(arg, sizeof(req)) ||
      !UAccess::copyin(&req, arg, sizeof(req))) return kerr(KError::Fault);
  if (req.reserved) return kerr(KError::Inval);
  auto allocation = allocate(req.pages);
  if (!allocation) return kerr(allocation.error());
  Run& run = **allocation;
  if (!PciDma::map(controller.requester(), run.pa, run.bytes)) {
    release_controller();
    return kerr(quarantined ? KError::Perm : KError::Io);
  }
  auto va = HwMapping::map(space, run.pa, run.bytes, /*device=*/false);
  if (!va) {
    release_controller();
    return kerr(va.error());
  }
  req.va = run.va = *va;
  req.address = run.pa + pci.dma_offset();
  if (ep.dead() || !valid_record(arg, sizeof(req)) ||
      !UAccess::copyout(arg, &req, sizeof(req))) {
    release_controller();
    return kerr(ep.dead() ? KError::Io : KError::Fault);
  }
  return kok();
}

}  // namespace

void service_xhci_start() {
  // Also called before scheduler startup; don't sleep or probe here.
  ready.store(true, std::memory_order_release);
}

KResult<int64_t> service_xhci_ioctl(ServiceEndpoint& ep, unsigned long req,
                                   uintptr_t arg) {
  if (ep.service_class() != DAVEOS_SERVICE_CLASS_USB_XHCI || ep.instance() != 0)
    return kerr_t<int64_t>(KError::Perm);
  PollWaitScope unwind;
  MutexGuard guard(lock);
  if (ep.dead() || !Process::current || Process::current->state != PROC_LIVE)
    return kerr_t<int64_t>(KError::Io);
  KStatus st;
  if (req == DAVEOS_SERVICE_IOC_XHCI_CLAIM) st = claim_controller(ep, arg);
  else if (req == DAVEOS_SERVICE_IOC_XHCI_DMA) st = grant_dma(ep, arg);
  else return kerr_t<int64_t>(KError::Notsup);
  if (!st) return kerr_t<int64_t>(st.error());
  return int64_t{0};
}

void service_xhci_shutdown(ServiceEndpoint* ep) {
  if (!ep || ep->service_class() != DAVEOS_SERVICE_CLASS_USB_XHCI) return;
  PollWaitScope unwind;
  MutexGuard guard(lock);
  if (ep == owner) release_controller();
}
