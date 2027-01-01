#include "ptrace.h"

#include "cpu.h"
#include "daveos_syscalls.h"
#include "irqsave.h"
#include "pidfd.h"
#include "pmm.h"
#include "process.h"
#include "signal.h"
#include "trapframe.h"
#include "uaccess.h"
#include "vmm.h"

#include <new>
#include <string.h>

/* Owned by tracer->attachments. Once a worker exits only its wait status
 * survives; neither the scheduler slot nor the thread stack is pinned. */
struct PtraceLink {
  Process* tracer;
  Thread* task;
  PtraceLink* next;
  uint32_t tid;       // as seen by tracer
  uint32_t wait_key;  // host PID for leaders, worker TID otherwise
  uint32_t options = 0;
  int status = 0;
  int injected = 0;
  uint64_t message = 0;
  bool pending = false;
  bool attaching = true;
  bool parked = false;
  bool syscall = false;
};

namespace {

bool may_attach_cred(Process* tracer, Process* target) {
  constexpr int kCapSysPtrace = 19;
  if (tracer == nullptr || target == nullptr) return false;
  if (Ns::capable(target->ns_.user.get(), kCapSysPtrace)) return true;
  return target->dumpable_ && tracer->uid() == target->uid() &&
         tracer->uid() == target->euid() && tracer->uid() == target->suid() &&
         tracer->gid() == target->gid() && tracer->gid() == target->egid() &&
         tracer->gid() == target->sgid();
}

}  // namespace

namespace Ptrace {

bool may_attach(Process* tracer, Process* target) {
  return may_attach_cred(tracer, target);
}

Thread* primary_thread(Process* p) {
  if (p == nullptr) {
    return nullptr;
  }
  if (p->thread != nullptr) {
    return p->thread;
  }
  return p->threads;
}

Thread* thread_by_tid(Process* p, uint64_t tid) {
  if (p == nullptr || tid == 0) {
    return nullptr;
  }
  for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
    if (t->tid == tid) {
      return t;
    }
  }
  return nullptr;
}

/* Registers and single-step follow the thread that stopped. The event
 * message is that thread's gettid (/proc/PID/task name) when the stop is
 * not a fork or exec event. */
Thread* stopped_thread(Process* target) {
  if (target->ptrace_syscall_thread_ != nullptr &&
      target->ptrace_syscall_thread_->proc == target) {
    return target->ptrace_syscall_thread_;
  }
  if (target->ptrace_event_ == 0) {
    if (Thread* t = thread_by_tid(target, target->ptrace_eventmsg_)) {
      return t;
    }
  }
  return primary_thread(target);
}

void regs_from_frame(DaveOsUserRegs* out, const TrapFrame* tf, uint64_t usp) {
  for (int i = 0; i < 31; i++) {
    out->regs[i] = tf->x[i];
  }
  out->sp = usp;
  out->pc = tf->elr;
  out->pstate = tf->spsr;
}

void regs_to_frame(TrapFrame* tf, const DaveOsUserRegs* in, Thread* thr) {
  for (int i = 0; i < 31; i++) {
    tf->x[i] = in->regs[i];
  }
  tf->elr = in->pc;
  tf->spsr = trap_user_pstate(in->pstate); /* force EL0t */
  if (thr != nullptr) {
    thr->user_sp = in->sp;
  }
}

void fpsimd_from_frame(DaveOsUserFpsimd* out, const TrapFrame* tf) {
  memcpy(out->vregs, tf->q, sizeof(out->vregs));
  out->fpsr = static_cast<uint32_t>(tf->fpsr);
  out->fpcr = static_cast<uint32_t>(tf->fpcr);
}

void fpsimd_to_frame(TrapFrame* tf, const DaveOsUserFpsimd* in) {
  memcpy(tf->q, in->vregs, sizeof(tf->q));
  tf->fpsr = in->fpsr;
  tf->fpcr = in->fpcr;
}

TrapFrame* tracee_user_frame(Thread* t) {
  if (t == nullptr) {
    return nullptr;
  }
  if (t->sp != nullptr && trap_from_el0(t->sp)) {
    return t->sp;
  }
  return t->user_tf;
}

void arm_singlestep(Thread* t) {
  TrapFrame* tf = tracee_user_frame(t);
  if (tf == nullptr) {
    return;
  }
  t->singlestep_ = 1;
  trap_set_single_step(tf, true);
}

void clear_singlestep(Thread* t) {
  if (t == nullptr) {
    return;
  }
  t->singlestep_ = 0;
  if (TrapFrame* tf = tracee_user_frame(t); tf != nullptr) {
    trap_set_single_step(tf, false);
  }
}

void retry_wait(const PtraceLink& link) {
  Process* p = link.tracer;
  Thread* waiter = p->wait_thread;
  if (!waiter || p->wait_infop_uaddr ||
      (p->wait_pid && p->wait_pid != link.wait_key)) return;
  // Recheck under the waiter's address space, not from a remote CPU's
  // IRQ path. No user access or sleeping before the context is saved.
  p->wait_thread = nullptr;
  p->wait_pid = 0;
  p->wait_options = 0;
  p->wait_status_uaddr = 0;
  thread_complete_io(*waiter, Ptrace::kRetryWait);
  scheduler.wake(*waiter);
}

void notify(PtraceLink& link, int status) {
  link.status = status;
  link.pending = true;
  retry_wait(link);
}

void stop_task(Thread* t, int sig, int event = 0, uint64_t msg = 0) {
  PtraceLink& link = *t->attachment;
  link.attaching = false;
  link.parked = t == scheduler.current;
  if (link.parked) {
    t->ptrace_frozen = true;
    t->state = THREAD_WAITING;
  }
  link.message = event ? msg : link.tid;
  notify(link, event ? daveos_wait_ptrace_event(event) : daveos_wait_stopped(sig));
}

void remove_link(PtraceLink* link) {
  PtraceLink** slot = &link->tracer->attachments;
  while (*slot != link) slot = &(*slot)->next;
  *slot = link->next;
  if (link->task) link->task->attachment = nullptr;
  delete link;
}

void resume_task(Thread* t, int sig, bool detach) {
  PtraceLink* link = t->attachment;
  const bool parked = link->parked;
  link->pending = false;
  link->parked = false;
  link->injected = sig;
  if (detach) {
    if (t->singlestep_) clear_singlestep(t);
    remove_link(link);
  }
  scheduler.resume_attached(*t, parked);
  if (sig == DAVEOS_SIGKILL) {
    (void)Process::kill(t->proc->id, sig);
  } else if (sig) {
    t->sig_pending |= daveos_sig_bit(sig);
  }
}

void resume_tracee(Process* p, int sig) {
  const bool finish_exit = p->ptrace_exit_pending_;
  if (p->state == PROC_STOPPED) {
    p->state = PROC_LIVE;
    p->ptrace_stop_ = false;
    p->ptrace_event_ = 0;
    p->stop_sig_ = 0;
    p->stop_wait_reported_ = false;
    /* Do not set cont_wait_pending_ for ptrace resume (job-control only).
     * Only threads this stop parked are woken. A sibling blocked in a
     * read keeps its WAITING state. */
    for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
      if (t->ptrace_hold_ && t->state == THREAD_WAITING) {
        t->ptrace_hold_ = 0;
        scheduler.wake(*t);
      }
    }
  }
  if (finish_exit) {
    Process::ptrace_finish_exit(p);
    return;
  }
  p->ptrace_injected_sig_ = 0;
  if (sig > 0 && daveos_sig_valid(sig) && sig != DAVEOS_SIGKILL) {
    p->ptrace_injected_sig_ = sig;
    p->sig_pending |= daveos_sig_bit(sig);
  } else if (sig == DAVEOS_SIGKILL) {
    (void)Process::kill(p->id, DAVEOS_SIGKILL);
  }
}

void clear_tracer(Process* p) {
  p->tracer_ = nullptr;
  p->ptrace_options_ = 0;
  p->ptrace_eventmsg_ = 0;
  p->ptrace_event_ = 0;
  p->ptrace_stop_ = false;
  p->ptrace_syscall_ = false;
  p->ptrace_syscall_thread_ = nullptr;
  p->ptrace_injected_sig_ = 0;
  for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
    clear_singlestep(t);
  }
}

// The word goes out through |out_uaddr|, as on Linux. Returning it would
// make a word that looks like -errno indistinguishable from a failed read.
int64_t peek_word(Process* target, uintptr_t addr, uintptr_t out_uaddr) {
  uint64_t word = 0;
  if (!UAccess::copyin_process(target, &word, addr, sizeof(word))) {
    return -DAVEOS_EFAULT;
  }
  if (out_uaddr == 0 || !UAccess::copyout(out_uaddr, &word, sizeof(word))) {
    return -DAVEOS_EFAULT;
  }
  return 0;
}

int64_t poke_word(Process* target, uintptr_t addr, uint64_t data) {
  if (!UAccess::poke_process(target, addr, &data, sizeof(data))) {
    return -DAVEOS_EFAULT;
  }
  cpu_icache_sync();
  return 0;
}

Thread* owned_stop(uint32_t tid) {
  Thread* t = Process::find_visible_thread(tid);
  if (!t) return nullptr;
  if (t->attachment && t->attachment->tracer == Process::current &&
      t->ptrace_frozen) return t;
  if ((t->uflags & THREAD_UF_MAIN) && t->proc->tracer_ == Process::current &&
      t->proc->ptrace_stop_) return stopped_thread(t->proc);
  return nullptr;
}

// Do any sleeping reads before entering UAccess, which keeps raw pointers
// into the tracee. An unaligned word can span two pages; reading the second
// can let a sibling replace the first with a new lazy mapping.
bool prepare_word(Process* target, uint32_t tid, uintptr_t addr) {
  if (addr < USER_VA_MIN || addr > USER_VA_MAX - sizeof(uint64_t) ||
      !Ptrace::owns_stop(tid, target)) return false;
  const uintptr_t first = addr & ~(PAGE_SIZE - 1u);
  const uintptr_t end = addr + sizeof(uint64_t);
  for (uintptr_t va = first; va < end; va += PAGE_SIZE) {
    if (!target->as.mapped(va) && target->private_file_at(va)) {
      if (!target->ensure_file_page(va, false, false, false, 0, tid) ||
          !Ptrace::owns_stop(tid, target)) return false;
    }
  }
  return target->as.mapped(first) || !target->private_file_at(first);
}

int64_t get_regset(uint32_t tid, int64_t which, uintptr_t iov_uaddr) {
  DaveOsIovec iov{};
  if (!UAccess::copyin(&iov, iov_uaddr, sizeof(iov))) {
    return -DAVEOS_EFAULT;
  }
  Thread* thr = owned_stop(tid);
  TrapFrame* tf = tracee_user_frame(thr);
  if (thr == nullptr || tf == nullptr) {
    return -DAVEOS_ESRCH;
  }
  if (which == DAVEOS_NT_PRSTATUS) {
    DaveOsUserRegs regs{};
    regs_from_frame(&regs, tf, thr->user_sp);
    uint64_t n = sizeof(regs);
    if (iov.iov_len < n) {
      n = iov.iov_len;
    }
    if (n > 0 &&
        !UAccess::copyout(iov.iov_base, &regs, static_cast<size_t>(n))) {
      return -DAVEOS_EFAULT;
    }
    iov.iov_len = sizeof(regs);
    if (!UAccess::copyout(iov_uaddr, &iov, sizeof(iov))) {
      return -DAVEOS_EFAULT;
    }
    return 0;
  }
  if (which == DAVEOS_NT_PRFPREG) {
    DaveOsUserFpsimd fp{};
    fpsimd_from_frame(&fp, tf);
    uint64_t n = sizeof(fp);
    if (iov.iov_len < n) {
      n = iov.iov_len;
    }
    if (n > 0 && !UAccess::copyout(iov.iov_base, &fp, static_cast<size_t>(n))) {
      return -DAVEOS_EFAULT;
    }
    iov.iov_len = sizeof(fp);
    if (!UAccess::copyout(iov_uaddr, &iov, sizeof(iov))) {
      return -DAVEOS_EFAULT;
    }
    return 0;
  }
  if (which == DAVEOS_NT_ARM_TLS) {
    uint64_t tls = thr->user_tls;
    uint64_t n = sizeof(tls);
    if (iov.iov_len < n) {
      n = iov.iov_len;
    }
    if (n > 0 &&
        !UAccess::copyout(iov.iov_base, &tls, static_cast<size_t>(n))) {
      return -DAVEOS_EFAULT;
    }
    iov.iov_len = sizeof(tls);
    if (!UAccess::copyout(iov_uaddr, &iov, sizeof(iov))) {
      return -DAVEOS_EFAULT;
    }
    return 0;
  }
  return -DAVEOS_EINVAL;
}

int64_t set_regset(uint32_t tid, int64_t which, uintptr_t iov_uaddr) {
  DaveOsIovec iov{};
  if (!UAccess::copyin(&iov, iov_uaddr, sizeof(iov))) {
    return -DAVEOS_EFAULT;
  }
  if (which == DAVEOS_NT_PRSTATUS) {
    DaveOsUserRegs regs{};
    size_t n = sizeof(regs);
    if (iov.iov_len < n) {
      n = static_cast<size_t>(iov.iov_len);
    }
    if (n < sizeof(regs)) {
      return -DAVEOS_EINVAL;
    }
    if (!UAccess::copyin(&regs, iov.iov_base, sizeof(regs))) {
      return -DAVEOS_EFAULT;
    }
    Thread* thr = owned_stop(tid);
    TrapFrame* tf = tracee_user_frame(thr);
    if (!tf) return -DAVEOS_ESRCH;
    regs_to_frame(tf, &regs, thr);
    return 0;
  }
  if (which == DAVEOS_NT_PRFPREG) {
    DaveOsUserFpsimd fp{};
    if (iov.iov_len < sizeof(fp)) {
      return -DAVEOS_EINVAL;
    }
    if (!UAccess::copyin(&fp, iov.iov_base, sizeof(fp))) {
      return -DAVEOS_EFAULT;
    }
    TrapFrame* tf = tracee_user_frame(owned_stop(tid));
    if (!tf) return -DAVEOS_ESRCH;
    fpsimd_to_frame(tf, &fp);
    return 0;
  }
  return -DAVEOS_EINVAL;
}

}  // namespace

namespace Ptrace {

bool is_traced(const Process* p) {
  return p != nullptr && p->tracer_ != nullptr;
}

bool owns_stop(uint32_t tid, const Process* target) {
  Thread* t = owned_stop(tid);
  return t && t->proc == target && t->proc->mm_ && t->proc->as.root;
}

uint32_t tracer_pid(const Thread* t) {
  if (!t || !t->proc) return 0;
  return Ns::visible_pid(t->attachment ? t->attachment->tracer : t->proc->tracer_);
}

uint32_t poll_wait(Process* tracer, uint32_t tid, int& status, bool& attached) {
  for (PtraceLink* link = tracer->attachments; link; link = link->next) {
    if (tid && tid != link->tid) continue;
    attached = true;
    if (!link->pending) continue;
    const uint32_t got = link->tid;
    status = link->status;
    link->pending = false;
    if (!link->task) remove_link(link);
    return got;
  }
  return 0;
}

void detach_all(Process* tracer) {
  while (PtraceLink* link = tracer->attachments) {
    if (link->task) resume_task(link->task, 0, true);
    else remove_link(link);
  }
  // TRACEME and inherited children can also outlive the debugger.
  if (!tracer->has_traced_processes_) return;
  tracer->has_traced_processes_ = false;
  for (size_t i = 1; i <= Process::pid_slots(); ++i) {
    Process* p = Process::find(static_cast<uint32_t>(i));
    if (!p || p->tracer_ != tracer) continue;
    const bool stopped = p->ptrace_stop_;
    clear_tracer(p);
    if (stopped) resume_tracee(p, 0);
  }
}

void before_thread_exit(int code) {
  Thread* t = scheduler.current;
  if (t && t->attachment && (t->attachment->options & DAVEOS_PTRACE_O_TRACEEXIT)) {
    stop_task(t, DAVEOS_SIGTRAP, DAVEOS_PTRACE_EVENT_EXIT, PROC_WAIT_EXITED(code));
    thread_block();
  }
}

void thread_exit(Thread* t, int status) {
  if (!t || !t->attachment) return;
  PtraceLink* link = t->attachment;
  t->attachment = nullptr;
  link->task = nullptr;
  // Forced teardown keeps the task off the run queue until unsched().
  // A poll waiter, however, must run to unwind its descriptor references.
  if (t->ptrace_frozen && (t->on_cpu || (t->uflags & THREAD_UF_POLL_WAIT)))
    scheduler.resume_attached(*t, false);
  // A real parent reaps a leader through the normal process wait path.
  if ((t->uflags & THREAD_UF_MAIN) && link->tracer == t->proc->parent) {
    remove_link(link);
  } else {
    notify(*link, status);
  }
}

bool stop_pending(Thread* t, TrapFrame* tf) {
  if (!t->attachment || !t->attachment->attaching) return false;
  t->sp = tf;
  stop_task(t, DAVEOS_SIGSTOP);
  return true;
}

bool signal_stop(Thread* t, int sig) {
  if (!t->attachment) return false;
  if (t->attachment->injected == sig) {
    t->attachment->injected = 0;
    return false;
  }
  stop_task(t, sig);
  return true;
}

bool wake_tracer(Process* tracee, int status) {
  Process* tracer = tracee->tracer_;
  if (tracer == nullptr) {
    return false;
  }
  Thread* waiter = nullptr;
  uintptr_t uaddr = 0;
  uintptr_t infop = 0;
  uint32_t pid = 0;
  {
    IrqSave lock;
    if (tracer->wait_thread == nullptr) {
      return false;
    }
    if (tracer->wait_pid != 0 && tracer->wait_pid != tracee->id) {
      return false;
    }
    /* waitpid reports a ptrace stop with or without WUNTRACED. waitid in
     * this kernel only waits for exit, and it records that with a siginfo
     * pointer and no status word. */
    if (tracer->wait_status_uaddr == 0 && tracer->wait_infop_uaddr != 0) {
      return false;
    }
    pid = Ns::pid_in(tracee, tracer->ns_.pid.get());
    uaddr = tracer->wait_status_uaddr;
    infop = tracer->wait_infop_uaddr;
    waiter = tracer->wait_thread;
    tracer->wait_thread = nullptr;
    tracer->wait_status_uaddr = 0;
    tracer->wait_infop_uaddr = 0;
    tracer->wait_pid = 0;
    tracer->wait_options = 0;
  }
  if (uaddr != 0 || infop != 0) {
    Process* saved = Process::current;
    Process::current = tracer;
    if (tracer->as.root != nullptr) {
      tracer->as.activate();
    }
    if (uaddr != 0) {
      (void)UAccess::copyout(uaddr, &status, sizeof(status));
    }
    if (infop != 0) {
      DaveosSiginfo info{};
      info.si_signo = DAVEOS_SIGCHLD;
      info.si_code = DAVEOS_CLD_STOPPED;
      info.si_pid = static_cast<int32_t>(pid);
      info.si_status = tracee->stop_sig_;
      (void)UAccess::copyout(infop, &info, sizeof(info));
    }
    Process::current = saved;
    if (saved != nullptr && saved->as.root != nullptr) {
      saved->as.activate();
    } else {
      AddrSpace::activate_kernel();
    }
  }
  thread_complete_io(*waiter, infop != 0 ? int64_t{0}
                                        : static_cast<int64_t>(pid));
  scheduler.wake(*waiter);
  return true;
}

void stop_for_tracer(Process* p, int sig, int event, uint64_t eventmsg,
                     bool stop_all) {
  if (p == nullptr) {
    return;
  }
  p->state = PROC_STOPPED;
  p->ptrace_stop_ = true;
  p->stop_sig_ = sig;
  p->stop_wait_reported_ = false;
  p->cont_wait_pending_ = false;
  p->ptrace_event_ = static_cast<uint8_t>(event);
  p->ptrace_eventmsg_ = eventmsg;

  if (stop_all) {
    for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
      if (t != scheduler.current) {
        scheduler.park(*t);
        t->ptrace_hold_ = 1;
      }
    }
  }

  int status = event != 0 ? daveos_wait_ptrace_event(event)
                          : daveos_wait_stopped(sig);
  if (wake_tracer(p, status)) {
    p->stop_wait_reported_ = true;
  }

  if (scheduler.current != nullptr && scheduler.current->proc == p) {
    scheduler.current->ptrace_hold_ = 1;
    scheduler.current->state = THREAD_WAITING;
  }
}

void apply_thread_debug(Thread* t) {
  /* Single-step control is per CPU, and so is the armed state: a flag shared
   * across CPUs let one CPU clear SS while another CPU still had it set, and
   * that CPU then single-stepped kernel code. Boot never arms it, so the
   * control register is not touched until single-step is used. */
  CpuLocal* cpu = this_cpu();
  const bool want = t != nullptr && t->singlestep_ != 0;
  if (!want && cpu->mdscr_ss == 0) {
    return;
  }
  cpu->mdscr_ss = want ? 1u : 0u;
  cpu_single_step_arm(want);
}

void on_breakpoint(TrapFrame* tf) {
  Process* p = Process::current;
  Thread* thr = scheduler.current;
  if (p == nullptr || thr == nullptr || tf == nullptr) {
    return;
  }
  thr->sp = tf;
  thr->user_sp = cpu_get_user_sp();
  if (thr->attachment) {
    stop_task(thr, DAVEOS_SIGTRAP);
    return;
  }
  if (!is_traced(p)) {
    return;
  }
  stop_for_tracer(p, DAVEOS_SIGTRAP, 0, thr->tid);
}

bool on_fault(TrapFrame* tf, int sig) {
  Process* p = Process::current;
  Thread* thr = scheduler.current;
  if (p == nullptr || thr == nullptr || tf == nullptr) {
    return false;
  }
  if (thr->attachment) {
    thr->sp = tf;
    return signal_stop(thr, sig);
  }
  if (!is_traced(p)) return false;
  if (p->ptrace_injected_sig_ == sig) {
    /* The tracer saw this fault and passed the signal on: deliver it. */
    p->ptrace_injected_sig_ = 0;
    return false;
  }
  thr->sp = tf;
  thr->user_sp = cpu_get_user_sp();
  stop_for_tracer(p, sig, 0, thr->tid);
  return true;
}

void on_soft_step(TrapFrame* tf) {
  Process* p = Process::current;
  Thread* thr = scheduler.current;
  if (p == nullptr || thr == nullptr || tf == nullptr) {
    return;
  }
  clear_singlestep(thr);
  thr->sp = tf;
  thr->user_sp = cpu_get_user_sp();
  /* Disarm single-step on this CPU until the next arm. */
  apply_thread_debug(nullptr);
  if (thr->attachment) {
    stop_task(thr, DAVEOS_SIGTRAP);
    return;
  }
  if (!is_traced(p)) {
    return;
  }
  stop_for_tracer(p, DAVEOS_SIGTRAP, 0, thr->tid);
}

KResult<int64_t> maybe_fork_event(Process* parent, Process* child,
                                  uint64_t clone_flags, int64_t child_pid) {
  (void)clone_flags;
  Thread* t = scheduler.current;
  PtraceLink* link = t ? t->attachment : nullptr;
  if (!parent || !child || (!link && !is_traced(parent))) {
    return child_pid;
  }
  const uint32_t opts = link ? link->options : parent->ptrace_options_;
  const bool want_fork =
      (opts & DAVEOS_PTRACE_O_TRACEFORK) != 0 ||
      (opts & DAVEOS_PTRACE_O_TRACEVFORK) != 0;
  const bool want_clone =
      (opts & DAVEOS_PTRACE_O_TRACECLONE) != 0;
  /* DaveOS clone-without-VM is process fork; treat as FORK unless only CLONE. */
  int event = 0;
  if (want_fork) {
    event = DAVEOS_PTRACE_EVENT_FORK;
  } else if (want_clone) {
    event = DAVEOS_PTRACE_EVENT_CLONE;
  }
  if (event == 0) {
    return child_pid;
  }

  /* Auto-attach child to the same tracer (Linux-like). */
  child->tracer_ = link ? link->tracer : parent->tracer_;
  child->tracer_->has_traced_processes_ = true;
  child->ptrace_options_ = opts;
  child->ptrace_syscall_ = link ? link->syscall : parent->ptrace_syscall_;
  const uint32_t visible_child = Ns::pid_in(child, child->tracer_->ns_.pid.get());
  stop_for_tracer(child, DAVEOS_SIGSTOP, 0, 0);

  if (link) {
    if (t->attachment != link) return child_pid;
    stop_task(t, DAVEOS_SIGTRAP, event, visible_child);
  } else {
    if (!is_traced(parent)) return child_pid;
    stop_for_tracer(parent, DAVEOS_SIGTRAP, event, visible_child);
  }
  if (scheduler.current != nullptr) {
    scheduler.current->block_result = child_pid;
    scheduler.current->has_block_result = 1;
  }
  return kerr_t<int64_t>(KError::IoBlock);
}

bool maybe_exec_event(Process* p) {
  Thread* t = scheduler.current;
  if (t && t->attachment) {
    PtraceLink& link = *t->attachment;
    const uint32_t old_tid = link.tid;
    if (link.wait_key != p->id) {
      // A wait for the retired worker TID must not remain parked forever.
      if (link.tracer->wait_pid == link.wait_key) retry_wait(link);
      link.tid = Ns::pid_in(p, link.tracer->ns_.pid.get());
      link.wait_key = p->id;
    }
    if (link.options & DAVEOS_PTRACE_O_TRACEEXEC) {
      stop_task(t, DAVEOS_SIGTRAP, DAVEOS_PTRACE_EVENT_EXEC, old_tid);
      return true;
    }
  }
  if (!is_traced(p) ||
      (p->ptrace_options_ & DAVEOS_PTRACE_O_TRACEEXEC) == 0) {
    return false;
  }
  stop_for_tracer(p, DAVEOS_SIGTRAP, DAVEOS_PTRACE_EVENT_EXEC, 0);
  return true;
}

bool maybe_exit_event(Process* p, int wait_status) {
  if (!is_traced(p) ||
      (p->ptrace_options_ & DAVEOS_PTRACE_O_TRACEEXIT) == 0) {
    return false;
  }
  if (p->ptrace_exit_pending_) {
    return false; /* already reported; proceed with real exit */
  }
  p->ptrace_exit_pending_ = true;
  p->ptrace_exit_code_ = wait_status;
  stop_for_tracer(p, DAVEOS_SIGTRAP, DAVEOS_PTRACE_EVENT_EXIT,
                  static_cast<uint64_t>(wait_status));
  return true;
}

int64_t sys_ptrace(int64_t request, int64_t pid, int64_t addr, int64_t data) {
  Process* self = Process::current;
  if (self == nullptr) {
    return -DAVEOS_EINVAL;
  }

  if (request == DAVEOS_PTRACE_TRACEME) {
    if (is_traced(self) || self->parent == nullptr) {
      return -DAVEOS_EPERM;
    }
    for (Thread* t = self->threads; t; t = t->proc_next) {
      if (t->attachment) return -DAVEOS_EPERM;
    }
    self->tracer_ = self->parent;
    self->parent->has_traced_processes_ = true;
    self->ptrace_options_ = 0;
    self->ptrace_event_ = 0;
    self->ptrace_eventmsg_ = 0;
    return 0;
  }

  if (pid <= 0 || pid > INT32_MAX) return -DAVEOS_ESRCH;
  Thread* task = Process::find_visible_thread(static_cast<uint32_t>(pid));
  if (!task) return -DAVEOS_ESRCH;
  Process* target = task->proc;
  PtraceLink* link = task->attachment;
  if (request == DAVEOS_PTRACE_ATTACH) {
    if (target == self || link || is_traced(target) ||
        !may_attach(self, target)) return -DAVEOS_EPERM;
    const uint32_t tid = static_cast<uint32_t>(pid);
    const uint32_t key = task->uflags & THREAD_UF_MAIN ? target->id : tid;
    link = new (std::nothrow) PtraceLink{self, task, self->attachments, tid, key};
    if (!link) return -DAVEOS_ENOMEM;
    self->attachments = link;
    task->attachment = link;
    if (scheduler.freeze_attached(*task)) stop_task(task, DAVEOS_SIGSTOP);
    return 0;
  }

  if (link) {
    if (link->tracer != self || (!task->ptrace_frozen && request != DAVEOS_PTRACE_KILL))
      return -DAVEOS_ESRCH;
    if (request == DAVEOS_PTRACE_KILL) {
      (void)Process::kill(target->id, DAVEOS_SIGKILL);
      return 0;
    }
    if (request == DAVEOS_PTRACE_CONT || request == DAVEOS_PTRACE_DETACH ||
        request == DAVEOS_PTRACE_SINGLESTEP || request == DAVEOS_PTRACE_SYSCALL) {
      if (data < 0 || data >= DAVEOS_NSIG) return -DAVEOS_EINVAL;
      if (request == DAVEOS_PTRACE_SINGLESTEP) {
        if (!tracee_user_frame(task)) return -DAVEOS_ESRCH;
        arm_singlestep(task);
      } else {
        clear_singlestep(task);
      }
      link->syscall = request == DAVEOS_PTRACE_SYSCALL;
      resume_task(task, static_cast<int>(data), request == DAVEOS_PTRACE_DETACH);
      return 0;
    }
  } else if (!(task->uflags & THREAD_UF_MAIN) || target->tracer_ != self) {
    return -DAVEOS_ESRCH;
  }

  switch (request) {
    case DAVEOS_PTRACE_DETACH: {
      int sig = static_cast<int>(data);
      /* Resume may finish a deferred exit and reap the process. */
      clear_tracer(target);
      resume_tracee(target, sig);
      return 0;
    }

    case DAVEOS_PTRACE_CONT: {
      target->ptrace_syscall_ = false;
      target->ptrace_syscall_thread_ = nullptr;
      for (Thread* t = target->threads; t != nullptr; t = t->proc_next) {
        clear_singlestep(t);
      }
      resume_tracee(target, static_cast<int>(data));
      return 0;
    }

    case DAVEOS_PTRACE_SYSCALL: {
      target->ptrace_syscall_ = true;
      for (Thread* t = target->threads; t != nullptr; t = t->proc_next) {
        clear_singlestep(t);
      }
      resume_tracee(target, static_cast<int>(data));
      return 0;
    }

    case DAVEOS_PTRACE_KILL: {
      clear_tracer(target);
      (void)Process::kill(target->id, DAVEOS_SIGKILL);
      return 0;
    }

    case DAVEOS_PTRACE_SINGLESTEP: {
      Thread* thr = stopped_thread(target);
      if (thr == nullptr || tracee_user_frame(thr) == nullptr) {
        return -DAVEOS_ESRCH;
      }
      target->ptrace_syscall_ = false;
      target->ptrace_syscall_thread_ = nullptr;
      arm_singlestep(thr);
      resume_tracee(target, static_cast<int>(data));
      return 0;
    }

    case DAVEOS_PTRACE_PEEKTEXT:
    case DAVEOS_PTRACE_PEEKDATA:
    case DAVEOS_PTRACE_POKETEXT:
    case DAVEOS_PTRACE_POKEDATA:
      if (!prepare_word(target, pid, addr)) return -DAVEOS_EFAULT;
      if (request == DAVEOS_PTRACE_PEEKTEXT || request == DAVEOS_PTRACE_PEEKDATA)
        return peek_word(target, static_cast<uintptr_t>(addr),
                         static_cast<uintptr_t>(data));
      return poke_word(target, static_cast<uintptr_t>(addr),
                       static_cast<uint64_t>(data));

    case DAVEOS_PTRACE_GETREGSET:
      return get_regset(pid, addr, static_cast<uintptr_t>(data));

    case DAVEOS_PTRACE_SETREGSET:
      return set_regset(pid, addr, static_cast<uintptr_t>(data));

    case DAVEOS_PTRACE_SETOPTIONS: {
      uint32_t opts = static_cast<uint32_t>(data);
      if ((opts & ~DAVEOS_PTRACE_O_MASK) != 0) {
        return -DAVEOS_EINVAL;
      }
      if (link) link->options = opts;
      else target->ptrace_options_ = opts;
      return 0;
    }

    case DAVEOS_PTRACE_GETEVENTMSG: {
      uint64_t msg = link ? link->message : target->ptrace_eventmsg_;
      if (data == 0 ||
          !UAccess::copyout(static_cast<uintptr_t>(data), &msg, sizeof(msg))) {
        return -DAVEOS_EFAULT;
      }
      return 0;
    }

    default:
      return -DAVEOS_EINVAL;
  }
}

int syscall_stop_sig(uint32_t options) {
  int sig = DAVEOS_SIGTRAP;
  if ((options & DAVEOS_PTRACE_O_TRACESYSGOOD) != 0) {
    sig |= 0x80;
  }
  return sig;
}

bool syscall_enter() {
  Process* p = Process::current;
  Thread* t = scheduler.current;
  if (t && t->attachment) {
    if (stop_pending(t, t->user_tf)) thread_block();
    if (!t->attachment || !t->attachment->syscall) return false;
    stop_task(t, syscall_stop_sig(t->attachment->options));
    thread_block();
    return t->attachment && t->attachment->syscall;
  }
  if (p == nullptr || t == nullptr || t->proc != p || !is_traced(p) ||
      !p->ptrace_syscall_ || p->state != PROC_LIVE) {
    return false;
  }
  p->ptrace_syscall_thread_ = t;
  /* Leave sibling threads running. Parking them aborts a sleep, and waking
   * every WAITING thread on resume would turn a blocked poll into a spin. */
  stop_for_tracer(p, syscall_stop_sig(p->ptrace_options_), 0, t->tid, false);
  thread_block();
  if (p->state != PROC_LIVE || !is_traced(p) || !p->ptrace_syscall_) {
    p->ptrace_syscall_thread_ = nullptr;
    return false;
  }
  return true;
}

void syscall_exit() {
  Process* p = Process::current;
  Thread* t = scheduler.current;
  if (t && t->attachment && t->attachment->syscall) {
    stop_task(t, syscall_stop_sig(t->attachment->options));
    thread_block();
    return;
  }
  if (p == nullptr || t == nullptr || t->proc != p || p->state != PROC_LIVE ||
      !is_traced(p) || !p->ptrace_syscall_) {
    if (p != nullptr) {
      p->ptrace_syscall_thread_ = nullptr;
    }
    return;
  }
  p->ptrace_syscall_thread_ = t;
  stop_for_tracer(p, syscall_stop_sig(p->ptrace_options_), 0, t->tid, false);
  thread_block();
  p->ptrace_syscall_thread_ = nullptr;
}

}  // namespace Ptrace
