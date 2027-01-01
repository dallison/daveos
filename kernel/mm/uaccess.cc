#include "uaccess.h"

#include "board.h"
#include "cpu.h"
#include "oom.h"
#include "pgtable.h"
#include "pmm.h"
#include "safety.h"
#include "process.h"
#include "vmm.h"

#include <stdint.h>
#include <string.h>

#define UACCESS_VA_MIN USER_VA_MIN
#define UACCESS_VA_MAX USER_VA_MAX

namespace {

KStatus user_range_ok(uintptr_t uaddr, size_t len) {
  if (len == 0) {
    return kok();
  }
  if (uaddr < UACCESS_VA_MIN || uaddr >= UACCESS_VA_MAX) {
    return kerr(KError::Inval);
  }
  if (uaddr + len < uaddr || uaddr + len > UACCESS_VA_MAX) {
    return kerr(KError::Inval);
  }
  return kok();
}

KStatus lookup_user_pte(AddrSpace* as, uintptr_t va, Pgtable::Leaf* out) {
  if (as == nullptr || as->root == nullptr || out == nullptr) {
    return kerr(KError::Inval);
  }
  if (va < UACCESS_VA_MIN || va >= UACCESS_VA_MAX) {
    return kerr(KError::Fault);
  }
  if (!Pgtable::lookup(as->root, va, out) || out->device) {
    return kerr(KError::Fault);
  }
  return kok();
}

KStatus copy_user_page(Process* proc, AddrSpace* as, VmPolicy pol,
                       uintptr_t uaddr, size_t len, int to_user, void* kdst,
                       const void* ksrc) {
  Pgtable::Leaf leaf;
  if (auto st = lookup_user_pte(as, uaddr, &leaf); !st) {
    uintptr_t page = uaddr & ~(PAGE_SIZE - 1u);
    /* A private file page is filled on the first kernel access too. */
    if (proc != nullptr && proc->ensure_file_page(page, to_user != 0) &&
        (st = lookup_user_pte(as, uaddr, &leaf))) {
      /* filled */
    } else if (as == nullptr || !pol.allow_stack_grow ||
               !as->grow_stack(page, pol.lock_future) ||
               !(st = lookup_user_pte(as, uaddr, &leaf))) {
      return st;
    }
  }
  if (to_user) {
    if (ksrc == nullptr) {
      return kerr(KError::Fault);
    }
    if (!leaf.el0_write) {
      /* COW pages are R/O until broken; break before the kernel store. */
      uintptr_t page = uaddr & ~(PAGE_SIZE - 1u);
      if (!as->make_writable(page, pol)) {
        return kerr(KError::Fault);
      }
      if (auto st = lookup_user_pte(as, uaddr, &leaf); !st) {
        return st;
      }
      if (!leaf.el0_write) {
        return kerr(KError::Fault);
      }
    }
  } else if (!leaf.el0_read || kdst == nullptr) {
    return kerr(KError::Fault);
  }

  /*
   * Copy through the kernel mapping of the frame, not the user VA. memcpy
   * via TTBR0 user addresses breaks if a timer preempts a kernel thread that
   * temporarily activated a foreign AddrSpace (apply_aspace clears TTBR0 when
   * the thread has no Process) — that was the 0x82002000 SYNC during virtio
   * park. PA→KVA is independent of the live TTBR0.
   */
  uintptr_t pa = leaf.pa;
  /* memfd_secret frames are not in the kernel map. Touching them faults. */
  if (pmm.is_secret(pa)) {
    return kerr(KError::Fault);
  }
  size_t page_off = static_cast<size_t>(uaddr & (PAGE_SIZE - 1u));
  FramePin pin(reinterpret_cast<void*>(phys_to_virt(pa)));
  if (pin.get() == nullptr) {
    return kerr(KError::Fault);
  }
  uint8_t* kpage = static_cast<uint8_t*>(pin.get()) + page_off;
  if (to_user) {
    memcpy(kpage, ksrc, len);
  } else {
    memcpy(kdst, kpage, len);
  }
  return kok();
}

KStatus copy_user(Process* proc, AddrSpace* as, VmPolicy pol, uintptr_t uaddr,
                  size_t len, int to_user, void* kdst, const void* ksrc) {
  if (len != 0 && ((to_user && ksrc == nullptr) ||
                   (!to_user && kdst == nullptr))) {
    return kerr(KError::Inval);
  }
  if (auto st = user_range_ok(uaddr, len); !st) {
    return st;
  }
  if (as == nullptr || as->root == nullptr) {
    return kerr(KError::Fault);
  }

  /* A copy can run with IRQs off or after the syscall has taken effect, so
   * it can neither wait for memory nor be rerun. Let it use the reserve. */
  OomKiller::ReserveScope reserve;
  uint8_t* kd = static_cast<uint8_t*>(kdst);
  const uint8_t* ks = static_cast<const uint8_t*>(ksrc);
  while (len > 0) {
    size_t page_off = static_cast<size_t>(uaddr & (PAGE_SIZE - 1u));
    size_t chunk = PAGE_SIZE - page_off;
    if (chunk > len) {
      chunk = len;
    }
    if (auto st = copy_user_page(proc, as, pol, uaddr, chunk, to_user, kd, ks);
        !st) {
      return st;
    }
    if (kd != nullptr) {
      kd += chunk;
    }
    if (ks != nullptr) {
      ks += chunk;
    }
    uaddr += chunk;
    len -= chunk;
  }
  return kok();
}

AddrSpace* current_as() {
  return Process::current != nullptr ? &Process::current->as : nullptr;
}

VmPolicy current_policy() {
  return Process::current != nullptr ? Process::current->vm_policy()
                                     : VmPolicy{};
}

}  // namespace

KStatus UAccess::copyin(void* dst, uintptr_t user_src, size_t len) {
  return copy_user(Process::current, current_as(), current_policy(), user_src,
                   len, 0, dst, nullptr);
}

KStatus UAccess::copyout(uintptr_t user_dst, const void* src, size_t len) {
  return copy_user(Process::current, current_as(), current_policy(), user_dst,
                   len, 1, nullptr, src);
}

KStatus UAccess::copyin_process(Process* p, void* dst, uintptr_t user_src,
                                size_t len) {
  if (p == nullptr) {
    return kerr(KError::Fault);
  }
  return copy_user(p, &p->as, p->vm_policy(), user_src, len, 0, dst, nullptr);
}

KStatus UAccess::copyout_process(Process* p, uintptr_t user_dst,
                                 const void* src, size_t len) {
  if (p == nullptr) {
    return kerr(KError::Fault);
  }
  return copy_user(p, &p->as, p->vm_policy(), user_dst, len, 1, nullptr, src);
}

KStatus UAccess::poke_process(Process* p, uintptr_t user_dst, const void* src,
                              size_t len) {
  if (p == nullptr || p->as.root == nullptr) {
    return kerr(KError::Fault);
  }
  if (auto st = user_range_ok(user_dst, len); !st) {
    return st;
  }
  if (auto st = p->prefault_files(user_dst, user_dst + len, true); !st) {
    return st;
  }
  const uint8_t* ks = static_cast<const uint8_t*>(src);
  while (len > 0) {
    const uintptr_t page = user_dst & ~(PAGE_SIZE - 1u);
    const size_t page_off = static_cast<size_t>(user_dst - page);
    size_t chunk = PAGE_SIZE - page_off;
    if (chunk > len) {
      chunk = len;
    }
    Pgtable::Leaf leaf;
    if (auto st = lookup_user_pte(&p->as, user_dst, &leaf); !st) {
      return st;
    }
    if (auto st = p->as.force_private(page); !st) {
      return st;
    }
    if (auto st = lookup_user_pte(&p->as, user_dst, &leaf); !st) {
      return st;
    }
    if (pmm.is_secret(leaf.pa)) {
      return kerr(KError::Fault);
    }
    FramePin pin(reinterpret_cast<void*>(phys_to_virt(leaf.pa)));
    if (pin.get() == nullptr) {
      return kerr(KError::Fault);
    }
    memcpy(static_cast<uint8_t*>(pin.get()) + page_off, ks,
           chunk);
    cpu_icache_sync();
    ks += chunk;
    user_dst += chunk;
    len -= chunk;
  }
  return kok();
}

KStatus UAccess::copyinstr(std::span<char> dst, uintptr_t user_src) {
  const size_t max = dst.size();
  for (size_t i = 0; i < max; i++) {
    char c = 0;
    if (auto st = copyin(&c, user_src + i, 1); !st) {
      return st;
    }
    dst[i] = c;
    if (c == '\0') {
      return kok();
    }
  }
  dst[max - 1] = '\0';
  return kerr(KError::Inval); /* not NUL-terminated within max */
}
