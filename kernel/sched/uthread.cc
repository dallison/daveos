#include "uthread.h"

#include "irqsave.h"
#include "mutex.h"
#include "process.h"
#include "uaccess.h"
#include "vmm.h"

#include <stdlib.h>

namespace UThread {

void free_user_resources(Thread* t) {
  if (t == nullptr || t->proc == nullptr) {
    return;
  }
  Process* p = t->proc;
  if (p->as.root == nullptr) {
    t->ustack_base = 0;
    t->ustack_size = 0;
    t->tls_base = 0;
    t->tls_size = 0;
    t->user_tls = 0;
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
    t->user_tls = 0;
  }
}

void link(Process* p, Thread* t, bool is_main) {
  if (p == nullptr || t == nullptr) {
    return;
  }
  t->proc = p;
  /*
   * Linux-like TIDs: the main thread's tid equals the process id (so
   * /proc/self/task/<pid> and gettid()==getpid() for the initial thread).
   * Extra threads take the next free process-local id, skipping the pid.
   */
  if (is_main) {
    t->tid = p->id;
  } else {
    uint32_t tid;
    do {
      tid = p->next_tid++;
      if (p->next_tid == 0) {
        p->next_tid = 1;
      }
    } while (tid == 0 || tid == p->id);
    t->tid = tid;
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
  (void)thread_cancel_io(*t);
  Process* p = t->proc;
  Thread* joiner = nullptr;
  uintptr_t result_uaddr = 0;
  int code = 0;
  {
    IrqSave lock;
    if ((t->uflags & THREAD_UF_EXITED) == 0) {
      t->uflags |= THREAD_UF_EXITED;
      if (p != nullptr && p->live_threads > 0) {
        p->live_threads--;
      }
    }
    t->state = THREAD_DEAD;
    joiner = t->joiner;
    result_uaddr = t->join_result_uaddr;
    code = t->exit_code;
    t->joiner = nullptr;
    t->join_result_uaddr = 0;
    if (joiner != nullptr) {
      thread_complete_io(*joiner, 0);
    }
  }

  free_user_resources(t);

  if (joiner != nullptr) {
    if (result_uaddr != 0 && p != nullptr && p->as.root != nullptr) {
      Process* saved = Process::current;
      Process::current = p;
      p->as.activate();
      (void)UAccess::copyout(result_uaddr, &code, sizeof(code));
      Process::current = saved;
      if (saved != nullptr && saved->as.root != nullptr) {
        saved->as.activate();
      } else {
        AddrSpace::activate_kernel();
      }
    }
    /* Join completes the reap. */
    t->uflags |= THREAD_UF_DETACHED;
    t->uflags &= static_cast<uint8_t>(~THREAD_UF_JOINABLE);
    scheduler.wake(*joiner);
  }

  if ((t->uflags & THREAD_UF_DETACHED) != 0 ||
      (t->uflags & THREAD_UF_JOINABLE) == 0) {
    if (p != nullptr) {
      unlink(p, t);
    }
    if (t->kstack != nullptr) {
      thread_free_kstack(t->kstack);
      t->kstack = nullptr;
      t->kstack_size = 0;
    }
    Mutex::release_thread(t);
    if (t == scheduler.current) {
      t->proc = nullptr;
      t->sp = nullptr;
      t->state = THREAD_UNUSED;
    } else {
      scheduler.free_thread(*t);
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
        scheduler.unsched(*t);
      }
      t->uflags |= THREAD_UF_DETACHED;
      t->uflags &= static_cast<uint8_t>(~THREAD_UF_JOINABLE);
      finish_exit(t);
    }
    t = next;
  }
}

}  // namespace UThread
