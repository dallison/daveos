#include "uthread.h"

#include "board.h"
#include "cpu.h"
#include "irqsave.h"
#include "pmm.h"
#include "process.h"
#include "uaccess.h"
#include "vmm.h"

#include <stdlib.h>
#include <string.h>

namespace {

uintptr_t align_up(uintptr_t v, uintptr_t a) {
  return (v + a - 1u) & ~(a - 1u);
}

KStatus map_user_thread_tramp(AddrSpace& as) {
  auto page = pmm.alloc();
  if (!page) {
    return kerr(KError::Nomem);
  }
  auto* code = static_cast<uint32_t*>(*page);
  /*
   * Worker entry (registers set by THREAD_CREATE):
   *   x19 = user_fn, x20 = arg, x21 = tls_init (or 0), x22 = tls_fini (or 0)
   *   tls_init → user_fn(arg) → tls_fini → THREAD_EXIT(result)
   */
  code[0] = 0xB4000055u; /* cbz x21, +2 */
  code[1] = 0xD63F02A0u; /* blr x21 */
  code[2] = 0xAA1403E0u; /* mov x0, x20 */
  code[3] = 0xD63F0260u; /* blr x19 */
  code[4] = 0xAA0003F3u; /* mov x19, x0 */
  code[5] = 0xB4000056u; /* cbz x22, +2 */
  code[6] = 0xD63F02C0u; /* blr x22 */
  code[7] = 0xAA1303E0u; /* mov x0, x19 */
  code[8] = 0xD2800270u; /* movz x16, #19 (THREAD_EXIT) */
  code[9] = 0xD4000001u; /* svc #0 */
  __asm__ __volatile__("dsb sy\n\tic iallu\n\tdsb sy\n\tisb" : : : "memory");
  if (auto st = as.map_page(USER_THREAD_TRAMP_BASE,
                            virt_to_phys(reinterpret_cast<uintptr_t>(*page)),
                            VMM_PAGE_RX_EL0);
      !st) {
    pmm.free(*page);
    return st;
  }
  return kok();
}

}  // namespace

namespace UThread {

KStatus map_tramp(AddrSpace& as) { return map_user_thread_tramp(as); }

KStatus alloc_tls(Process* p, uintptr_t* base_out, size_t* size_out,
                  uint64_t* tp_out) {
  if (p == nullptr || base_out == nullptr || size_out == nullptr ||
      tp_out == nullptr) {
    return kerr(KError::Inval);
  }
  size_t memsz = p->tls_memsz;
  size_t align = p->tls_align != 0 ? p->tls_align : 16u;
  if (align < 16u) {
    align = 16u;
  }
  if (memsz == 0) {
    /* Tiny stub so TPIDR is non-null even without PT_TLS. */
    memsz = 256u;
  }
  size_t block = static_cast<size_t>(
      align_up(AARCH64_TLS_TCB_SIZE + memsz, align < PAGE_SIZE ? PAGE_SIZE : align));
  auto mapped = p->mmap(0, block, DAVEOS_PROT_READ | DAVEOS_PROT_WRITE,
                        DAVEOS_MAP_PRIVATE | DAVEOS_MAP_ANONYMOUS, -1, 0);
  if (!mapped) {
    return kerr(mapped.error());
  }
  uintptr_t base = static_cast<uintptr_t>(*mapped);
  /* Zero (anon COW zero page already); copy .tdata if present. */
  if (p->tls_filesz > 0 && p->tls_image != nullptr &&
      p->tls_file_off + p->tls_filesz <= p->tls_image_len) {
    Process* saved = Process::current;
    Process::current = p;
    p->as.activate();
    (void)UAccess::copyout(base + AARCH64_TLS_TCB_SIZE,
                           p->tls_image + p->tls_file_off, p->tls_filesz);
    Process::current = saved;
    if (saved != nullptr && saved->as.l1 != nullptr) {
      saved->as.activate();
    } else {
      AddrSpace::activate_kernel();
    }
  }
  *base_out = base;
  *size_out = block;
  *tp_out = base;
  return kok();
}

void free_user_resources(Thread* t) {
  if (t == nullptr || t->proc == nullptr) {
    return;
  }
  Process* p = t->proc;
  if (p->as.l1 == nullptr) {
    t->ustack_base = 0;
    t->ustack_size = 0;
    t->tls_base = 0;
    t->tls_size = 0;
    t->tpidr_el0 = 0;
    return;
  }
  if (t->ustack_base != 0 && t->ustack_size != 0) {
    (void)p->munmap(t->ustack_base, t->ustack_size);
    t->ustack_base = 0;
    t->ustack_size = 0;
  }
  if (t->tls_base != 0 && t->tls_size != 0) {
    (void)p->munmap(t->tls_base, t->tls_size);
    t->tls_base = 0;
    t->tls_size = 0;
    t->tpidr_el0 = 0;
  }
}

void link(Process* p, Thread* t, bool is_main) {
  if (p == nullptr || t == nullptr) {
    return;
  }
  t->proc = p;
  t->tid = p->next_tid++;
  if (p->next_tid == 0) {
    p->next_tid = 1;
  }
  t->uflags = is_main ? (THREAD_UF_MAIN) : (THREAD_UF_JOINABLE);
  t->proc_next = p->threads;
  p->threads = t;
  p->live_threads++;
  if (is_main) {
    p->thread = t;
  }
}

void unlink(Process* p, Thread* t) {
  if (p == nullptr || t == nullptr) {
    return;
  }
  Thread** link = &p->threads;
  while (*link != nullptr) {
    if (*link == t) {
      *link = t->proc_next;
      break;
    }
    link = &(*link)->proc_next;
  }
  t->proc_next = nullptr;
  if (p->thread == t) {
    p->thread = p->threads;
  }
}

void finish_exit(Thread* t) {
  if (t == nullptr) {
    return;
  }
  Process* p = t->proc;
  if ((t->uflags & THREAD_UF_EXITED) == 0) {
    t->uflags |= THREAD_UF_EXITED;
    if (p != nullptr && p->live_threads > 0) {
      p->live_threads--;
    }
  }
  t->state = THREAD_DEAD;

  free_user_resources(t);

  Thread* joiner = t->joiner;
  uintptr_t result_uaddr = t->join_result_uaddr;
  int code = t->exit_code;
  t->joiner = nullptr;
  t->join_result_uaddr = 0;

  if (joiner != nullptr) {
    if (result_uaddr != 0 && p != nullptr && p->as.l1 != nullptr) {
      Process* saved = Process::current;
      Process::current = p;
      p->as.activate();
      (void)UAccess::copyout(result_uaddr, &code, sizeof(code));
      Process::current = saved;
      if (saved != nullptr && saved->as.l1 != nullptr) {
        saved->as.activate();
      } else {
        AddrSpace::activate_kernel();
      }
    }
    /* Join completes the reap. */
    t->uflags |= THREAD_UF_DETACHED;
    t->uflags &= static_cast<uint8_t>(~THREAD_UF_JOINABLE);
    if (joiner->sp != nullptr) {
      joiner->sp->x[0] = 0;
    }
    scheduler.wake(joiner);
  }

  if ((t->uflags & THREAD_UF_DETACHED) != 0 ||
      (t->uflags & THREAD_UF_JOINABLE) == 0) {
    if (p != nullptr) {
      unlink(p, t);
    }
    if (t->kstack != nullptr) {
      free(t->kstack);
      t->kstack = nullptr;
      t->kstack_size = 0;
    }
    if (t == scheduler.current) {
      t->proc = nullptr;
      t->sp = nullptr;
      t->state = THREAD_UNUSED;
    } else {
      scheduler.free_thread(t);
    }
  }
}

void kill_others(Process* p, Thread* keep) {
  if (p == nullptr) {
    return;
  }
  Thread* t = p->threads;
  while (t != nullptr) {
    Thread* next = t->proc_next;
    if (t != keep && (t->uflags & THREAD_UF_EXITED) == 0) {
      if (t != scheduler.current) {
        scheduler.unsched(t);
      }
      t->uflags |= THREAD_UF_DETACHED;
      t->uflags &= static_cast<uint8_t>(~THREAD_UF_JOINABLE);
      finish_exit(t);
    }
    t = next;
  }
}

}  // namespace UThread
