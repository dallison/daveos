#include "vmm.h"

#include "board.h"
#include "cpu.h"
#include "fault.h"
#include "pgtable.h"
#include "pmm.h"
#include "safety.h"

#include <new>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace {

/* ELF loads populate frames through the kernel mapping. The dynamic
 * linker also writes code into RW pages before mprotect makes them RX.
 * Publish the final frame before exposing either executable mapping. */
void publish_code(uintptr_t pa, unsigned flags) {
  if (flags != VMM_PAGE_RX_EL0 && flags != VMM_PAGE_RWX_EL0) {
    return;
  }
  /* A secret frame has no kernel mapping to clean. */
  if (pmm.is_secret(pa)) {
    return;
  }
  FramePin pin(reinterpret_cast<void*>(phys_to_virt(pa)));
  if (pin.get() == nullptr) {
    return;
  }
  cpu_sync_exec_page(reinterpret_cast<uintptr_t>(pin.get()));
}

/* Make the COW leaf at |va| private and writable. Exclusive private frames
 * are upgraded in place. */
KStatus break_cow_pte(uint64_t* root, uintptr_t va) {
  Pgtable::Leaf e;
  if (!Pgtable::lookup(root, va, &e) || !e.cow || !e.want_rw) {
    return kerr(KError::Fault);
  }
  void* old = reinterpret_cast<void*>(phys_to_virt(e.pa));
  FramePin old_pin(old);
  if (old_pin.get() == nullptr) {
    return kerr(KError::Fault);
  }
  uint16_t refs = pmm.refcount(old);
  /*
   * Exclusive private frames can be upgraded in place. The shared zero page
   * must never be — even with refs==1 (the permanent pin) — or every future
   * anon/COW mapping inherits the dirtied contents.
   */
  if (refs == 1 && old != pmm.zero_page()) {
    Pgtable::Leaf w;
    w.pa = e.pa;
    w.prot = e.prot == VMM_PAGE_RWX_EL0 ? VMM_PAGE_RWX_EL0 : VMM_PAGE_RW_EL0;
    if (auto st = Pgtable::install(root, va, w); !st) {
      return st;
    }
    cpu_tlb_invalidate_va(va);
    return kok();
  }
  /* The memcpy below fills every byte, so skip the allocator memset. */
  auto page = pmm.alloc(PageUse::User, false);
  if (!page) {
    return kerr(KError::Nomem);
  }
  FramePin new_pin(*page);
  FramePin old_pin2(old);
  if (new_pin.get() == nullptr || old_pin2.get() == nullptr) {
    pmm.free(*page);
    return kerr(KError::Fault);
  }
  memcpy(new_pin.get(), old_pin2.get(), PAGE_SIZE);
  Pgtable::Leaf w;
  w.pa = virt_to_phys(reinterpret_cast<uintptr_t>(*page));
  w.prot = e.prot == VMM_PAGE_RWX_EL0 ? VMM_PAGE_RWX_EL0 : VMM_PAGE_RW_EL0;
  if (auto st = Pgtable::install(root, va, w); !st) {
    pmm.free(*page);
    return st;
  }
  pmm.unref(old);
  cpu_tlb_invalidate_va(va);
  return kok();
}

}  // namespace

void Vmm::init() {}

KStatus AddrSpace::create() {
  state_ = new (std::nothrow) State{};
  if (!state_) return kerr(KError::Nomem);
  auto st = Pgtable::create(&root);
  if (!st) {
    delete state_;
    state_ = nullptr;
  }
  return st;
}

KStatus AddrSpace::map_page(uintptr_t va, uintptr_t pa, unsigned flags,
                            unsigned marks) {
  Pgtable::Leaf cur;
  if (Pgtable::lookup(root, va, &cur)) {
    return kerr(KError::Exist);
  }
  Pgtable::Leaf leaf;
  leaf.pa = pa;
  leaf.prot = flags;
  leaf.shared = (marks & VMM_MARK_SHARED) != 0;
  leaf.locked = (marks & VMM_MARK_LOCKED) != 0;
  leaf.device = (marks & VMM_MARK_DEVICE) != 0;
  if (!leaf.device) {
    publish_code(pa, flags);
  }
  return Pgtable::install(root, va, leaf);
}

bool AddrSpace::mapped(uintptr_t va) const {
  if ((va & (PAGE_SIZE - 1u)) != 0) {
    return false;
  }
  Pgtable::Leaf e;
  return Pgtable::lookup(root, va, &e);
}

bool AddrSpace::resident(uintptr_t va) const {
  Pgtable::Leaf e;
  return (va & (PAGE_SIZE - 1u)) == 0 && Pgtable::lookup(root, va, &e) &&
         e.pa != pmm.zero_page_phys();
}

void AddrSpace::unmap_page(uintptr_t va) {
  if (root == nullptr) {
    return;
  }
  Pgtable::Leaf e;
  if (!Pgtable::lookup(root, va, &e)) {
    return;
  }
  if (!e.device) {
    pmm.unref(reinterpret_cast<void*>(phys_to_virt(e.pa)));
  }
  Pgtable::clear(root, va);
  cpu_tlb_invalidate_va(va);
}

KStatus AddrSpace::protect_page(uintptr_t va, unsigned flags) {
  if (root == nullptr) {
    return kerr(KError::Inval);
  }
  Pgtable::Leaf e;
  if (!Pgtable::lookup(root, va, &e)) {
    return kerr(KError::Inval);
  }
  uintptr_t pa = e.pa;
  void* frame = reinterpret_cast<void*>(phys_to_virt(pa));
  /* Keep SHARED/LOCKED; drop COW — mprotect implies a concrete mapping. */
  Pgtable::Leaf n;
  n.shared = e.shared;
  n.locked = e.locked;
  n.device = e.device;
  if (e.device) {
    n.pa = pa;
    n.prot = flags;
    KStatus st = Pgtable::install(root, va, n);
    if (st) {
      cpu_tlb_invalidate_va(va);
    }
    return st;
  }
  /*
   * Dropping COW without a private copy would install the shared zero page
   * (or any other multi-ref frame) as a concrete mapping. A later writable
   * mprotect — or a fresh RW install — then dirties memory every future
   * anon mapping still expects to be zero.
   */
  if (!n.shared && (frame == pmm.zero_page() || pmm.refcount(frame) > 1)) {
    /* The memcpy below fills every byte, so skip the allocator memset. */
    auto page = pmm.alloc(PageUse::User, false);
    if (!page) {
      return kerr(KError::Nomem);
    }
    FramePin dst(*page);
    FramePin src(frame);
    if (dst.get() == nullptr || src.get() == nullptr) {
      pmm.free(*page);
      return kerr(KError::Fault);
    }
    memcpy(dst.get(), src.get(), PAGE_SIZE);
    pmm.unref(frame);
    pa = virt_to_phys(reinterpret_cast<uintptr_t>(*page));
  }
  n.pa = pa;
  n.prot = flags;
  publish_code(pa, flags);
  if (auto st = Pgtable::install(root, va, n); !st) {
    return st;
  }
  cpu_tlb_invalidate_va(va);
  return kok();
}

KStatus AddrSpace::protect_range(uintptr_t va, size_t len, unsigned flags) {
  if (va + len < va) {
    return kerr(KError::Inval);
  }
  /* POSIX: an unmapped page anywhere in the range is ENOMEM, and the
   * range is left unchanged. */
  for (uintptr_t a = va; a < va + len; a += PAGE_SIZE) {
    if (!Pgtable::lookup(root, a, nullptr)) {
      return kerr(KError::Nomem);
    }
  }
  for (uintptr_t a = va; a < va + len; a += PAGE_SIZE) {
    if (auto st = protect_page(a, flags); !st) {
      return st;
    }
  }
  set_vma_prot(va, va + len, flags);
  return kok();
}

KStatus AddrSpace::map_zero_page(uintptr_t va, unsigned flags) {
  if (mapped(va)) {
    return kerr(KError::Exist);
  }
  Pgtable::Leaf leaf;
  leaf.pa = pmm.zero_page_phys();
  leaf.prot = flags;
  leaf.cow = leaf.want_rw = vmm_prot_wants_write(flags);
  if (auto st = Pgtable::install(root, va, leaf); !st) {
    return st;
  }
  pmm.ref(pmm.zero_page());
  return kok();
}

KStatus AddrSpace::map_anon(uintptr_t va, size_t len, unsigned flags,
                            bool locked, bool account, bool noreserve) {
  if (va + len < va) {
    return kerr(KError::Inval);
  }
  Pgtable::Leaf existing;
  uintptr_t first = va;
  if (Pgtable::next(root, &first, va + len, &existing)) {
    return kerr(KError::Exist);
  }
  /* A PROT_NONE reservation needs no translations until mprotect grants
   * access. Allocators can reserve terabytes and use just a few pages. */
  if (flags == VMM_PAGE_NONE_EL0 && !locked) {
    return note_vma(va, va + len, flags, false, account, noreserve);
  }

  const bool wr = vmm_prot_wants_write(flags);
  for (uintptr_t a = va; a < va + len; a += PAGE_SIZE) {
    if (!locked) {
      if (auto st = map_zero_page(a, flags); !st) {
        unmap_range(va, a - va);
        return st;
      }
      continue;
    }
    Pgtable::Leaf leaf;
    leaf.prot = flags;
    leaf.pa = pmm.zero_page_phys();
    leaf.locked = true;
    void* frame = pmm.zero_page();
    if (wr) {
      /* Exclusive zeroed frame — no COW, already resident. */
      auto page = pmm.alloc(PageUse::User);
      if (!page) {
        unmap_range(va, a - va);
        return kerr(KError::Nomem);
      }
      FramePin zpin(*page);
      if (zpin.get() == nullptr) {
        pmm.free(*page);
        unmap_range(va, a - va);
        return kerr(KError::Fault);
      }
      memset(zpin.get(), 0, PAGE_SIZE);
      leaf.pa = virt_to_phys(reinterpret_cast<uintptr_t>(*page));
      frame = *page;
    }
    if (auto st = Pgtable::install(root, a, leaf); !st) {
      if (wr) {
        pmm.free(frame);
      }
      unmap_range(va, a - va);
      return st;
    }
    if (frame == pmm.zero_page()) {
      pmm.ref(pmm.zero_page());
    }
  }
  if (auto st = note_vma(va, va + len, flags, false, account, noreserve); !st) {
    unmap_range(va, len);
    return st;
  }
  return kok();
}

void AddrSpace::unmap_range(uintptr_t va, size_t len) {
  Pgtable::Leaf leaf;
  uintptr_t a = va;
  while (Pgtable::next(root, &a, va + len, &leaf)) {
    unmap_page(a);
    a += PAGE_SIZE;
  }
}

KStatus AddrSpace::clone_from(AddrSpace& src) {
  contract_assert(src.root != nullptr);
  if (auto st = create(); !st) {
    return st;
  }

  uintptr_t va = 0;
  Pgtable::Leaf e;
  while (Pgtable::next(src.root, &va, Pgtable::kUserEnd, &e)) {
    if (e.device) {
      /* Device MMIO grants are never inherited across fork(). */
      va += PAGE_SIZE;
      continue;
    }
    void* frame = reinterpret_cast<void*>(phys_to_virt(e.pa));
    pmm.ref(frame);

    Pgtable::Leaf child = e;
    if (e.locked) {
      /* Locked: eager private copy; parent stays privately writable. */
      pmm.unref(frame); /* drop the provisional share ref */
      /* The memcpy below fills every byte, so skip the allocator memset. */
      auto page = pmm.alloc(PageUse::User, false);
      if (!page) {
        destroy();
        return kerr(KError::Nomem);
      }
      FramePin dst(*page);
      FramePin src(frame);
      if (dst.get() == nullptr || src.get() == nullptr) {
        pmm.free(*page);
        destroy();
        return kerr(KError::Fault);
      }
      memcpy(dst.get(), src.get(), PAGE_SIZE);
      child.pa = virt_to_phys(reinterpret_cast<uintptr_t>(*page));
      child.cow = false;
      if (auto st = Pgtable::install(root, va, child); !st) {
        pmm.free(*page);
        destroy();
        return st;
      }
      /* Parent mapping unchanged. */
    } else if (e.shared) {
      /* MAP_SHARED: keep RW in both parent and child. */
      if (auto st = Pgtable::install(root, va, child); !st) {
        pmm.unref(frame);
        destroy();
        return st;
      }
      /* Parent mapping already shared; leave it alone. */
    } else {
      /* Writable (or intended-writable) pages become COW-shared. */
      if (vmm_prot_wants_write(child.prot)) {
        child.cow = true;
        child.want_rw = true;
      } else if (e.el0_write) {
        child.cow = true;
        child.want_rw = true;
        child.prot = VMM_PAGE_RW_EL0;
      }
      if (auto st = Pgtable::install(root, va, child); !st) {
        pmm.unref(frame);
        destroy();
        return st;
      }
      /* Write-protect the parent in place. */
      if (auto st = Pgtable::install(src.root, va, child); !st) {
        destroy();
        return st;
      }
    }
    va += PAGE_SIZE;
  }
  cpu_tlb_invalidate_all();
  if (auto st = copy_vmas(src); !st) {
    destroy();
    return st;
  }
  return kok();
}

void AddrSpace::census(Census* out) const {
  *out = Census{};
  if (root == nullptr) {
    return;
  }
  out->table_pages = Pgtable::table_count(root);
  uintptr_t va = 0;
  Pgtable::Leaf e;
  while (Pgtable::next(root, &va, Pgtable::kUserEnd, &e)) {
    /* Device MMIO grants and other non-PMM leaves are not allocator
     * frames. pmm.refcount() asserts in_ram(), and /proc/PID/status
     * walks every process through this census. */
    if (e.device || !pmm.in_ram(e.pa)) {
      va += PAGE_SIZE;
      continue;
    }
    if (e.pa == pmm.zero_page_phys()) {
      out->zero_pages++;
    } else if (pmm.refcount(reinterpret_cast<void*>(phys_to_virt(e.pa))) > 1) {
      out->shared_pages++;
    } else {
      out->local_pages++;
    }
    va += PAGE_SIZE;
  }
}

void AddrSpace::share_from(const AddrSpace& src) {
  state_ = src.state_;
  ++state_->refs;
  root = src.root;
}

void AddrSpace::destroy() {
  if (state_ && --state_->refs == 0) {
    free_vmas();
    Pgtable::destroy(root);
    delete state_;
  }
  state_ = nullptr;
  root = nullptr;
}

void AddrSpace::take_from(AddrSpace& other) {
  destroy();
  root = other.root;
  state_ = other.state_;
  other.root = nullptr;
  other.state_ = nullptr;
}

void AddrSpace::swap(AddrSpace& other) {
  uint64_t* tmp_root = root;
  root = other.root;
  other.root = tmp_root;
  State* tmp_state = state_;
  state_ = other.state_;
  other.state_ = tmp_state;
}

void AddrSpace::activate() const {
  if (root != nullptr) {
    Pgtable::activate(root);
  }
}

void AddrSpace::activate_kernel() { Pgtable::activate_empty(); }

bool AddrSpace::stack_growable(uintptr_t va) {
  return va >= USER_STACK_LIMIT && va < USER_STACK_TOP;
}

KStatus AddrSpace::grow_stack(uintptr_t va, bool locked) {
  if (!stack_growable(va)) {
    return kerr(KError::Fault);
  }
  if (mapped(va)) {
    return kok();
  }
  return map_anon(va, PAGE_SIZE, VMM_PAGE_RW_EL0, locked);
}

VmmFault AddrSpace::handle_fault(uintptr_t far, uint64_t esr, VmPolicy policy) {
  uintptr_t va = far & ~(PAGE_SIZE - 1u);
  Pgtable::Leaf e;
  if (!Pgtable::lookup(root, va, &e)) {
    if (!policy.allow_stack_grow) {
      return VmmFault::Fatal;
    }
    /* Unmapped: grow the high user stack if FAR is in the stack window. */
    auto st = grow_stack(va, policy.lock_future);
    if (st) {
      return VmmFault::Handled;
    }
    return st.error() == KError::Nomem ? VmmFault::Oom : VmmFault::Fatal;
  }

  /* Another CPU can populate this page (including text readahead) between
   * the hardware translation fault and our acquisition of the kernel lock.
   * Retry only if the installed leaf now permits the faulting access. */
  if (fault_is_translation(esr)) {
    bool allowed = fault_is_write(esr) ? e.el0_write : e.el0_read;
    if (fault_is_exec(esr)) {
      allowed = e.prot == VMM_PAGE_RX_EL0 || e.prot == VMM_PAGE_RWX_EL0;
    }
    if (allowed) {
      cpu_tlb_invalidate_va(va);
      return VmmFault::Handled;
    }
  }
  if (!fault_is_write(esr)) {
    /* Read/exec fault on a mapped page — permission or true bug. */
    return VmmFault::Fatal;
  }
  // Two CPUs can trap on the same COW page before either takes the kernel
  // lock. If the other fault already made it writable, retry the store.
  if (e.el0_write && fault_is_data_permission(esr)) {
    cpu_tlb_invalidate_va(va);
    return VmmFault::Handled;
  }
  if (e.locked) {
    /* Locked pages must already be privately writable. */
    return VmmFault::Fatal;
  }
  if (!policy.allow_cow) {
    return VmmFault::Fatal;
  }
  if (auto st = break_cow_pte(root, va); !st) {
    return st.error() == KError::Nomem ? VmmFault::Oom : VmmFault::Fatal;
  }
  return VmmFault::Handled;
}

KStatus AddrSpace::prefault_writable(uintptr_t va, size_t len) {
  if (va + len < va) {
    return kerr(KError::Inval);
  }
  for (uintptr_t a = va; a < va + len; a += PAGE_SIZE) {
    Pgtable::Leaf e;
    if (!Pgtable::lookup(root, a, &e)) {
      return kerr(KError::Fault);
    }
    if (e.cow && e.want_rw) {
      if (auto st = break_cow_pte(root, a); !st) {
        return st;
      }
    }
  }
  return kok();
}

bool AddrSpace::lock_fresh_page(uintptr_t va) {
  Pgtable::Leaf e;
  if (!Pgtable::lookup(root, va, &e) || e.shared || e.locked) {
    return false;
  }
  if (e.cow || !e.el0_write) {
    if (!break_cow_pte(root, va)) {
      return false;
    }
    if (!Pgtable::lookup(root, va, &e)) {
      return false;
    }
  }
  void* frame = reinterpret_cast<void*>(phys_to_virt(e.pa));
  if (frame == pmm.zero_page()) {
    return false;
  }
  e.locked = true;
  e.cow = false;
  e.want_rw = false;
  if (auto st = Pgtable::install(root, va, e); !st) {
    return false;
  }
  cpu_tlb_invalidate_va(va);
  return true;
}

KStatus AddrSpace::force_private(uintptr_t va) {
  Pgtable::Leaf e;
  if (!Pgtable::lookup(root, va, &e)) {
    return kerr(KError::Fault);
  }
  if (e.shared) {
    return kok();
  }
  /* Device MMIO is not a PMM frame and is never copy-on-write. */
  if (e.device || !pmm.in_ram(e.pa)) {
    return kok();
  }
  /* fork shares a read-only page (program text) by reference count alone,
   * with no COW mark, so the count decides whether the frame is shared. */
  void* old = reinterpret_cast<void*>(phys_to_virt(e.pa));
  const bool sole = pmm.refcount(old) == 1 && old != pmm.zero_page();
  if (sole && !e.cow) {
    return kok();
  }
  /* End the share without making the page EL0-writable: keep e.prot (R+X). */
  Pgtable::Leaf w = e;
  w.cow = false;
  w.want_rw = false;
  if (sole) {
    if (auto st = Pgtable::install(root, va, w); !st) {
      return st;
    }
    cpu_tlb_invalidate_va(va);
    return kok();
  }
  /* The memcpy below fills every byte, so skip the allocator memset. */
  auto page = pmm.alloc(PageUse::User, false);
  if (!page) {
    return kerr(KError::Nomem);
  }
  FramePin dst(*page);
  FramePin src(old);
  if (dst.get() == nullptr || src.get() == nullptr) {
    pmm.free(*page);
    return kerr(KError::Fault);
  }
  memcpy(dst.get(), src.get(), PAGE_SIZE);
  w.pa = virt_to_phys(reinterpret_cast<uintptr_t>(*page));
  if (auto st = Pgtable::install(root, va, w); !st) {
    pmm.free(*page);
    return st;
  }
  pmm.unref(old);
  cpu_tlb_invalidate_va(va);
  return kok();
}

KStatus AddrSpace::make_writable(uintptr_t va, VmPolicy policy) {
  if (!mapped(va)) {
    if (!policy.allow_stack_grow) {
      return kerr(KError::Fault);
    }
    if (auto st = grow_stack(va, policy.lock_future); !st) {
      return st;
    }
  }
  Pgtable::Leaf e;
  if (!Pgtable::lookup(root, va, &e)) {
    return kerr(KError::Fault);
  }
  if (e.el0_write) {
    return kok();
  }
  if (e.locked || !policy.allow_cow) {
    return kerr(KError::Fault);
  }
  return break_cow_pte(root, va);
}

KStatus AddrSpace::lock_range(uintptr_t va, size_t len, size_t* newly_locked) {
  *newly_locked = 0;
  for (uintptr_t a = va; a < va + len; a += PAGE_SIZE) {
    if (!mapped(a)) {
      if (!stack_growable(a)) {
        return kerr(KError::Fault);
      }
      if (auto st = grow_stack(a, true); !st) {
        return st;
      }
      (*newly_locked)++;
      continue;
    }

    Pgtable::Leaf e;
    if (!Pgtable::lookup(root, a, &e)) {
      return kerr(KError::Fault);
    }
    if (e.locked) {
      continue;
    }

    /* Prefault: break COW so the page is privately resident. */
    if (e.want_rw && (e.cow || !e.el0_write)) {
      if (auto st = break_cow_pte(root, a); !st) {
        return st;
      }
      if (!Pgtable::lookup(root, a, &e)) {
        return kerr(KError::Fault);
      }
    }

    e.cow = false;
    e.locked = true;
    if (auto st = Pgtable::install(root, a, e); !st) {
      return st;
    }
    cpu_tlb_invalidate_va(a);
    (*newly_locked)++;
  }
  return kok();
}

KStatus AddrSpace::unlock_range(uintptr_t va, size_t len, size_t* unlocked) {
  *unlocked = 0;
  Pgtable::Leaf e;
  for (uintptr_t a = va; Pgtable::next(root, &a, va + len, &e); a += PAGE_SIZE) {
    if (!e.locked) {
      continue;
    }
    e.locked = false;
    if (auto st = Pgtable::install(root, a, e); !st) {
      return st;
    }
    cpu_tlb_invalidate_va(a);
    (*unlocked)++;
  }
  return kok();
}

KStatus AddrSpace::lock_resident(size_t* newly_locked) {
  *newly_locked = 0;
  uintptr_t va = 0;
  Pgtable::Leaf e;
  while (Pgtable::next(root, &va, Pgtable::kUserEnd, &e)) {
    if (e.device || !pmm.in_ram(e.pa)) {
      va += PAGE_SIZE;
      continue;
    }
    void* frame = reinterpret_cast<void*>(phys_to_virt(e.pa));
    if (!e.shared && !e.locked && frame != pmm.zero_page()) {
      if (e.cow || pmm.refcount(frame) > 1) {
        if (!e.want_rw || !break_cow_pte(root, va)) {
          va += PAGE_SIZE;
          continue;
        }
        if (!Pgtable::lookup(root, va, &e)) {
          return kerr(KError::Fault);
        }
      }
      e.locked = true;
      e.cow = false;
      e.want_rw = false;
      if (auto st = Pgtable::install(root, va, e); !st) {
        return st;
      }
      cpu_tlb_invalidate_va(va);
      (*newly_locked)++;
    }
    va += PAGE_SIZE;
  }
  return kok();
}

KStatus AddrSpace::discard_private(uintptr_t va, size_t len) {
  if (va + len < va) {
    return kerr(KError::Inval);
  }
  for (uintptr_t a = va; a < va + len; a += PAGE_SIZE) {
    Pgtable::Leaf e;
    if (!Pgtable::lookup(root, a, &e)) {
      return kerr(KError::Nomem);
    }
    if (e.shared || e.locked) {
      continue;
    }
    void* frame = reinterpret_cast<void*>(phys_to_virt(e.pa));
    if (frame == pmm.zero_page()) {
      continue;
    }
    unsigned prot = e.prot;
    unmap_page(a);
    Pgtable::Leaf n;
    n.pa = pmm.zero_page_phys();
    n.prot = prot;
    if (vmm_prot_wants_write(prot)) {
      n.cow = true;
      n.want_rw = true;
    }
    if (auto st = Pgtable::install(root, a, n); !st) {
      return st;
    }
    pmm.ref(pmm.zero_page());
    cpu_tlb_invalidate_va(a);
  }
  return kok();
}

KStatus AddrSpace::lock_all_mapped(size_t* newly_locked) {
  *newly_locked = 0;
  uintptr_t va = 0;
  Pgtable::Leaf e;
  while (Pgtable::next(root, &va, Pgtable::kUserEnd, &e)) {
    size_t n = 0;
    if (auto st = lock_range(va, PAGE_SIZE, &n); !st) {
      return st;
    }
    *newly_locked += n;
    va += PAGE_SIZE;
  }
  return kok();
}

KStatus AddrSpace::unlock_all_mapped(size_t* unlocked) {
  *unlocked = 0;
  uintptr_t va = 0;
  Pgtable::Leaf e;
  while (Pgtable::next(root, &va, Pgtable::kUserEnd, &e)) {
    if (e.locked) {
      e.locked = false;
      if (auto st = Pgtable::install(root, va, e); !st) {
        return st;
      }
      cpu_tlb_invalidate_va(va);
      (*unlocked)++;
    }
    va += PAGE_SIZE;
  }
  return kok();
}

KStatus AddrSpace::commit_stack(size_t bytes, size_t* newly_locked) {
  *newly_locked = 0;
  if (bytes == 0) {
    return kok();
  }
  if (bytes > USER_STACK_MAX) {
    bytes = USER_STACK_MAX;
  }
  bytes = (bytes + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u);
  uintptr_t start = USER_STACK_TOP - bytes;
  if (start < USER_STACK_LIMIT) {
    start = USER_STACK_LIMIT;
    bytes = USER_STACK_TOP - start;
  }
  return lock_range(start, bytes, newly_locked);
}

void AddrSpace::for_each_mapped_range(VmRangeFn fn, void* arg) const {
  if (fn == nullptr || root == nullptr) {
    return;
  }
  bool have = false;
  VmMappedRange cur{};
  uintptr_t va = 0;
  Pgtable::Leaf e;
  while (Pgtable::next(root, &va, Pgtable::kUserEnd, &e)) {
    const unsigned prot = e.prot;
    const bool shared = e.shared;
    if (have && cur.end == va && cur.prot == prot && cur.shared == shared) {
      cur.end = va + PAGE_SIZE;
    } else {
      if (have && !fn(cur, arg)) {
        return;
      }
      cur.start = va;
      cur.end = va + PAGE_SIZE;
      cur.prot = prot;
      cur.shared = shared;
      have = true;
    }
    va += PAGE_SIZE;
  }
  if (have) {
    (void)fn(cur, arg);
  }
}

void AddrSpace::free_vmas() {
  while (state_->head != nullptr) {
    VmArea* n = state_->head->next;
    delete state_->head;
    state_->head = n;
  }
}

KStatus AddrSpace::copy_vmas(const AddrSpace& src) {
  VmArea* tail = nullptr;
  for (VmArea* s = src.vmas(); s != nullptr; s = s->next) {
    auto* n = new (std::nothrow) VmArea{};
    if (n == nullptr) {
      return kerr(KError::Nomem);
    }
    n->start = s->start;
    n->end = s->end;
    n->prot = s->prot;
    n->shared = s->shared;
    n->account = s->account;
    n->noreserve = s->noreserve;
    if (tail == nullptr) {
      state_->head = n;
    } else {
      tail->next = n;
    }
    tail = n;
  }
  return kok();
}

void AddrSpace::coalesce_vmas() {
  VmArea* v = vmas();
  while (v != nullptr && v->next != nullptr) {
    VmArea* n = v->next;
    if (v->end == n->start && v->prot == n->prot && v->shared == n->shared &&
        v->account == n->account && v->noreserve == n->noreserve) {
      v->end = n->end;
      v->next = n->next;
      delete n;
      continue;
    }
    v = v->next;
  }
}

KStatus AddrSpace::note_vma(uintptr_t start, uintptr_t end, unsigned prot,
                            bool shared, bool account, bool noreserve) {
  if (end <= start || (start & (PAGE_SIZE - 1u)) != 0 ||
      (end & (PAGE_SIZE - 1u)) != 0) {
    return kerr(KError::Inval);
  }
  for (VmArea* v = vmas(); v != nullptr; v = v->next) {
    if (v->start <= start && v->end >= end && v->prot == prot &&
        v->shared == shared && v->account == account &&
        v->noreserve == noreserve) {
      return kok();
    }
  }
  if (!forget_vma(start, end)) {
    return kerr(KError::Nomem);
  }
  auto* n = new (std::nothrow) VmArea{};
  if (n == nullptr) {
    return kerr(KError::Nomem);
  }
  n->start = start;
  n->end = end;
  n->prot = prot;
  n->shared = shared;
  n->account = account;
  n->noreserve = noreserve;
  VmArea** link = &state_->head;
  while (*link != nullptr && (*link)->start < start) {
    link = &(*link)->next;
  }
  n->next = *link;
  *link = n;
  coalesce_vmas();
  return kok();
}

bool AddrSpace::forget_vma(uintptr_t start, uintptr_t end) {
  if (!state_ || end <= start) {
    return true;
  }
  VmArea** link = &state_->head;
  while (*link != nullptr) {
    VmArea* v = *link;
    if (v->end <= start) {
      link = &v->next;
      continue;
    }
    if (v->start >= end) {
      break;
    }
    if (v->start >= start && v->end <= end) {
      *link = v->next;
      delete v;
      continue;
    }
    if (v->start < start && v->end > end) {
      /* Keep both sides. On OOM leave this record unchanged. */
      auto* right = new (std::nothrow) VmArea{};
      if (right == nullptr) {
        return false;
      }
      right->start = end;
      right->end = v->end;
      right->prot = v->prot;
      right->shared = v->shared;
      right->account = v->account;
      right->noreserve = v->noreserve;
      right->next = v->next;
      v->end = start;
      v->next = right;
      return true;
    }
    if (v->start < start) {
      v->end = start;
      link = &v->next;
      continue;
    }
    v->start = end;
    link = &v->next;
  }
  return true;
}

void AddrSpace::set_vma_prot(uintptr_t start, uintptr_t end, unsigned prot) {
  VmArea* v = vmas();
  while (v != nullptr && v->start < end) {
    if (v->end <= start || v->prot == prot) {
      v = v->next;
      continue;
    }
    if (v->start < start) {
      auto* right = new (std::nothrow) VmArea{};
      if (right == nullptr) {
        return;
      }
      right->start = start;
      right->end = v->end;
      right->prot = v->prot;
      right->shared = v->shared;
      right->account = v->account;
      right->noreserve = v->noreserve;
      right->next = v->next;
      v->end = start;
      v->next = right;
      v = right;
      continue;
    }
    if (v->end > end) {
      auto* right = new (std::nothrow) VmArea{};
      if (right == nullptr) {
        return;
      }
      right->start = end;
      right->end = v->end;
      right->prot = v->prot;
      right->shared = v->shared;
      right->account = v->account;
      right->noreserve = v->noreserve;
      right->next = v->next;
      v->end = end;
      v->prot = prot;
      v->next = right;
      break;
    }
    v->prot = prot;
    v = v->next;
  }
  coalesce_vmas();
}

void AddrSpace::for_each_vma(VmRangeFn fn, void* arg) const {
  for (VmArea* v = vmas(); v != nullptr; v = v->next) {
    VmMappedRange range{v->start, v->end, v->prot, v->shared};
    if (!fn(range, arg)) {
      return;
    }
  }
}

uintptr_t AddrSpace::find_hole(uintptr_t start, uintptr_t end,
                               size_t len) const {
  if (len == 0 || start >= end || end - start < len) {
    return 0;
  }
  uintptr_t cur = start;
  for (VmArea* v = vmas(); v != nullptr; v = v->next) {
    if (v->end <= cur) {
      continue;
    }
    if (v->start >= end) {
      break;
    }
    if (v->start > cur && v->start - cur >= len) {
      return cur;
    }
    if (v->end > cur) {
      cur = v->end;
      if (cur >= end || end - cur < len) {
        return 0;
      }
    }
  }
  if (end - cur >= len) {
    return cur;
  }
  return 0;
}

namespace {

bool area_charges(bool account, bool noreserve, bool shared, unsigned prot) {
  return account && !noreserve && !shared && vmm_prot_wants_write(prot);
}

}  // namespace

size_t AddrSpace::committed() const {
  size_t n = 0;
  for (VmArea* v = vmas(); v != nullptr; v = v->next) {
    if (area_charges(v->account, v->noreserve, v->shared, v->prot)) {
      n += v->end - v->start;
    }
  }
  return n;
}

int64_t AddrSpace::commit_delta(uintptr_t start, uintptr_t end,
                               unsigned prot) const {
  int64_t delta = 0;
  const bool new_write = vmm_prot_wants_write(prot);
  for (VmArea* v = vmas(); v != nullptr; v = v->next) {
    if (v->end <= start || v->start >= end) {
      continue;
    }
    if (!v->account || v->noreserve || v->shared) {
      continue;
    }
    const bool old_write = vmm_prot_wants_write(v->prot);
    if (old_write == new_write) {
      continue;
    }
    uintptr_t a = v->start > start ? v->start : start;
    uintptr_t b = v->end < end ? v->end : end;
    int64_t bytes = static_cast<int64_t>(b - a);
    delta += new_write ? bytes : -bytes;
  }
  return delta;
}

unsigned AddrSpace::prot_at(uintptr_t va, uintptr_t* end) const {
  for (VmArea* v = vmas(); v != nullptr; v = v->next) {
    if (va >= v->start && va < v->end) {
      if (end != nullptr) {
        *end = v->end;
      }
      return v->prot;
    }
  }
  return 0;
}

void AddrSpace::change_vma_prot(uintptr_t start, uintptr_t end, unsigned prot) {
  set_vma_prot(start, end, prot);
}
