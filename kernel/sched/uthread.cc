#include "uthread.h"

#include "intc.h"
#include "irqsave.h"
#include "landlock.h"
#include "mutex.h"
#include "process.h"
#include "ptrace.h"
#include "seccomp.h"
#include "smp.h"
#include "uaccess.h"
#include "vmm.h"

#include <stdlib.h>

namespace UThread {

void free_user_resources(Thread* t) {
  if (t == nullptr || t->proc == nullptr) {
    return;
  }
  // Release file references here, never during a scheduler context switch.
#if DAVEOS_CONFIG_BPF
  Seccomp::detach(*t);
#endif
  auto* domain = t->landlock;
  t->landlock = nullptr;
  Landlock::release(domain);
  Process* p = t->proc;
  // Forced teardown of a suspended vfork caller must leave its mappings
  // to the shared address space. The child may already have been orphaned.
  Process* child = t->vfork_child ? Process::find(t->vfork_child) : nullptr;
  if (child && child->parent == p && child->vfork_waiter_tid_ == t->tid)
    child->vfork_waiter_tid_ = 0;
  t->vfork_child = 0;
  if (p->as.root == nullptr ||
      (child && (child->mm_ == p->mm_ || child->exec_old_mm_ == p->mm_))) {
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

/* Disjoint from namespace PIDs and procfs's synthetic kernel PIDs. Do not
 * immediately recycle a detached thread's ID when its TCB is reused. The
 * kernel lock serializes link/unlink; even joinable zombies retain a tid. */
static uint32_t alloc_worker_tid() {
  constexpr uint32_t first = DAVEOS_PID_CAP + 1;
  constexpr uint32_t limit = 0xc00000;
  static_assert(limit - first > THREAD_CAP);
  static uint32_t next = first;
  static bool wrapped = false;
  for (;;) {
    if (next == limit) {
      next = first;
      wrapped = true;
    }
    const uint32_t id = next++;
    if (!wrapped) return id;
    bool taken = false;
    for (size_t i = 0; i < scheduler.slot_count(); ++i) {
      Thread* t = scheduler.thread_slot(i);
      if (t && t->tid == id && t->proc) {
        taken = true;
        break;
      }
    }
    if (!taken) return id;
  }
}

void link(Process* p, Thread* t, bool is_main) {
  if (p == nullptr || t == nullptr) {
    return;
  }
  t->proc = p;
  t->tid = is_main ? Ns::pid_in(p, p->ns_.pid.get()) : alloc_worker_tid();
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

namespace {

void nudge_thread(Thread* t) {
  if (t == nullptr) {
    return;
  }
  const uint8_t on = t->on_cpu;
  if (on == 0) {
    return;
  }
  const uint32_t cpu = static_cast<uint32_t>(on - 1u);
  const uint32_t self = this_cpu()->index;
  if (cpu == self || cpu >= g_cpu_count || g_cpus[cpu].online == 0) {
    return;
  }
  Intc::send_ipi(cpu, 0);
}

bool thread_still_on_cpu(const Thread* t) {
  if (t == nullptr || t == scheduler.current) {
    return false;
  }
  if (t->on_cpu != 0) {
    return true;
  }
  /* on_cpu can lag a switch. A CPU whose current or switch_prev is |t| is
   * still executing on that thread's stack. */
  const uint32_t n = g_cpu_count == 0 ? 1u : g_cpu_count;
  for (uint32_t i = 0; i < n && i < kMaxCpus; i++) {
    if (g_cpus[i].current == t || g_cpus[i].switch_prev == t) {
      return true;
    }
  }
  return false;
}

}  // namespace

void finish_exit(Thread* t) {
  if (t == nullptr) {
    return;
  }
  /* Another CPU is still running this thread or sitting on its stack.
   * Freeing the TCB or the kernel stack now is a use-after-free. */
  if (thread_still_on_cpu(t)) {
    t->uflags |= THREAD_UF_EXIT_REQ | THREAD_UF_DETACHED;
    t->uflags &= static_cast<uint8_t>(~THREAD_UF_JOINABLE);
    nudge_thread(t);
    return;
  }
  Ptrace::thread_exit(t, PROC_WAIT_EXITED(t->exit_code));
  t->uflags |= THREAD_UF_EXIT_REQ;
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

  if (p != nullptr && p->exiting_ && !others_remain(p, nullptr) &&
      p->state == PROC_LIVE) {
    // Closing the last descriptors can block on disk. Keep the last
    // thread and kernel stack attached until reap, as in do_exit().
    // complete_exit can itself reap p and t through a pending waitpid.
    Mutex::release_thread(t);
    p->complete_exit();
    return;
  }

  if ((t->uflags & THREAD_UF_DETACHED) != 0 ||
      (t->uflags & THREAD_UF_JOINABLE) == 0) {
    if (p != nullptr) {
      unlink(p, t);
    }
    thread_release_kstack(t);
    Mutex::release_thread(t);
    if (t == scheduler.current) {
      t->proc = nullptr;
      t->sp = nullptr;
      t->state = THREAD_UNUSED;
    } else {
      scheduler.free_thread(*t);
    }
  }

  if (p != nullptr && p->exit_waiter_ != nullptr &&
      !others_remain(p, p->exit_waiter_)) {
    Thread* waiter = p->exit_waiter_;
    p->exit_waiter_ = nullptr;
    scheduler.wake(*waiter);
  }
  if (p != nullptr && p->exiting_ && !others_remain(p, nullptr) &&
      (p->state == PROC_LIVE || p->state == PROC_STOPPED)) {
    p->complete_exit();
  }
}

bool others_remain(Process* p, Thread* keep) {
  if (p == nullptr) {
    return false;
  }
  for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
    if (t == keep) {
      continue;
    }
    if ((t->uflags & THREAD_UF_EXITED) != 0) {
      continue;
    }
    return true;
  }
  return false;
}

bool exit_if_requested() {
  Thread* t = scheduler.current;
  if (t == nullptr || (t->uflags & THREAD_UF_EXIT_REQ) == 0) {
    return false;
  }
  if ((t->uflags & THREAD_UF_EXITED) != 0) {
    t->state = THREAD_DEAD;
    return true;
  }
  finish_exit(t);
  return true;
}

void kill_others(Process* p, Thread* keep) {
  if (p == nullptr) {
    return;
  }
  Thread* t = p->threads;
  while (t != nullptr) {
    Thread* next = t->proc_next;
    if (t != keep && (t->uflags & THREAD_UF_EXITED) == 0) {
      t->uflags |= THREAD_UF_DETACHED | THREAD_UF_EXIT_REQ;
      t->uflags &= static_cast<uint8_t>(~THREAD_UF_JOINABLE);
      Ptrace::thread_exit(t, p->exit_status);
      (void)thread_cancel_io(*t);
      if ((t->uflags & THREAD_UF_POLL_WAIT) != 0) {
        // The suspended syscall owns the poll waiters and file pins. Let
        // it unwind before exit_if_requested() tears down the kernel stack.
        // If it waits for a mutex, only unlock() may wake it.
        if (t->waiting_mutex == nullptr) {
          scheduler.wake_io(*t);
        }
      } else if (t->on_cpu != 0 && t != scheduler.current) {
        if (t->state == THREAD_WAITING || t->state == THREAD_SLEEPING) {
          scheduler.wake(*t);
        }
        nudge_thread(t);
      } else {
        if (t != scheduler.current) {
          scheduler.unsched(*t);
        }
        finish_exit(t);
      }
    }
    t = next;
  }
}

}  // namespace UThread
