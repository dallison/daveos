#include "pidfd.h"

#include "irqsave.h"
#include "poll.h"
#include "process.h"
#include "sched.h"
#include "signal.h"
#include "thread.h"
#include "uaccess.h"
#include "vfs.h"
#include "vmm.h"

#include <new>

namespace {

void wake_one(Thread* t) {
  if (t != nullptr && t->state == THREAD_WAITING) {
    scheduler.wake(*t);
  }
}

void set_result(Thread* t, int64_t result) {
  if (t == nullptr) {
    return;
  }
  thread_complete_io(*t, result);
}

void fill_siginfo(DaveosSiginfo* info, uint32_t pid, int status) {
  if (info == nullptr) {
    return;
  }
  *info = {};
  info->si_signo = DAVEOS_SIGCHLD;
  info->si_pid = static_cast<int32_t>(pid);
  if (daveos_wait_signaled(status)) {
    info->si_code = DAVEOS_CLD_KILLED;
    info->si_status = daveos_wait_term_sig(status);
  } else {
    info->si_code = DAVEOS_CLD_EXITED;
    info->si_status = daveos_wait_exit_code(status);
  }
}

}  // namespace

std::unique_ptr<PidFd> PidFd::create(Process* target) {
  auto pfd = std::unique_ptr<PidFd>(new (std::nothrow) PidFd());
  if (!pfd || target == nullptr) {
    return {};
  }
  IrqSave lock;
  pfd->pid_ = target->id;
  pfd->target_ = target;
  if (target->state == PROC_ZOMBIE) {
    pfd->exited_ = true;
    pfd->exit_status_ = target->exit_status;
  }
  pfd->next_ = target->pidfds_;
  target->pidfds_ = pfd.get();
  return pfd;
}

PidFd::~PidFd() {
  IrqSave lock;
  unlink_from_process();
  if (wait_ != nullptr) {
    set_result(wait_, -1);
    wake_one(wait_);
    wait_ = nullptr;
    wait_proc_ = nullptr;
    wait_info_uaddr_ = 0;
  }
  pollers_.wake_all();
}

void PidFd::unlink_from_process() {
  if (target_ == nullptr) {
    return;
  }
  PidFd** link = &target_->pidfds_;
  while (*link != nullptr) {
    if (*link == this) {
      *link = next_;
      break;
    }
    link = &(*link)->next_;
  }
  target_ = nullptr;
  next_ = nullptr;
}

void PidFd::on_exit(int status) {
  exited_ = true;
  exit_status_ = status;
  pollers_.wake_all();

  if (wait_ == nullptr) {
    return;
  }
  Thread* w = wait_;
  Process* proc = wait_proc_;
  uintptr_t info_uaddr = wait_info_uaddr_;
  wait_ = nullptr;
  wait_proc_ = nullptr;
  wait_info_uaddr_ = 0;

  int64_t result = -1;
  Process* child = Process::find(pid_);
  if (child != nullptr && child->state == PROC_ZOMBIE && proc != nullptr &&
      child->parent == proc) {
    DaveosSiginfo info{};
    fill_siginfo(&info, pid_, child->exit_status);
    int st = 0;
    /*
     * exit_with clears Process::current before notify, so require_child
     * must not depend on current; parent was checked above.
     */
    if (Process::wait(pid_, &st, 0)) {
      reaped_ = true;
      unlink_from_process();
      if (info_uaddr != 0) {
        Process* saved = Process::current;
        Process::current = proc;
        if (proc->as.root != nullptr) {
          proc->as.activate();
        }
        (void)UAccess::copyout(info_uaddr, &info, sizeof(info));
        Process::current = saved;
        if (saved != nullptr && saved->as.root != nullptr) {
          saved->as.activate();
        } else {
          AddrSpace::activate_kernel();
        }
      }
      result = 0;
    }
  }
  set_result(w, result);
  wake_one(w);
}

void PidFd::notify_process_exit(Process* p, int status) {
  if (p == nullptr) {
    return;
  }
  /* Snapshot: on_exit may reap and unlink entries. */
  PidFd* snap[32];
  size_t n = 0;
  for (PidFd* f = p->pidfds_; f != nullptr && n < 32; f = f->next_) {
    snap[n++] = f;
  }
  for (size_t i = 0; i < n; i++) {
    snap[i]->on_exit(status);
  }
}

KResult<int64_t> PidFd::wait_uaddr(uintptr_t info_uaddr, int options) {
  IrqSave lock;
  if (reaped_) {
    return kerr_t<int64_t>(KError::NotFound);
  }
  Process* self = Process::current;
  if (self == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }

  Process* child = Process::find(pid_);
  if (child != nullptr && child->state == PROC_ZOMBIE) {
    if (child->parent != self) {
      return kerr_t<int64_t>(KError::Inval);
    }
    DaveosSiginfo local{};
    fill_siginfo(&local, pid_, child->exit_status);
    int st = 0;
    if (auto stt = Process::wait(pid_, &st, 1); !stt) {
      return kerr_t<int64_t>(stt.error());
    }
    reaped_ = true;
    unlink_from_process();
    if (info_uaddr != 0 &&
        !UAccess::copyout(info_uaddr, &local, sizeof(local))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    return static_cast<int64_t>(0);
  }
  if (child == nullptr || child->parent != self) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if ((options & DAVEOS_WNOHANG) != 0) {
    if (info_uaddr != 0) {
      DaveosSiginfo empty{};
      if (!UAccess::copyout(info_uaddr, &empty, sizeof(empty))) {
        return kerr_t<int64_t>(KError::Fault);
      }
    }
    return static_cast<int64_t>(0);
  }
  if (wait_ != nullptr || io_nonblock_now() || scheduler.current == nullptr) {
    return kerr_t<int64_t>(KError::Again);
  }
  wait_ = scheduler.current;
  wait_proc_ = self;
  wait_info_uaddr_ = info_uaddr;
  thread_arm_io_cancel(*scheduler.current, &PidFd::cancel_wait_io, this);
  scheduler.current->state = THREAD_WAITING;
  return kerr_t<int64_t>(KError::IoBlock);
}

bool PidFd::cancel_wait_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* self = static_cast<PidFd*>(ctx);
  IrqSave lock;
  if (self->wait_ != t) {
    return false;
  }
  self->wait_ = nullptr;
  self->wait_proc_ = nullptr;
  self->wait_info_uaddr_ = 0;
  return true;
}

KStatus PidFd::send_signal(int sig) {
  if (reaped_ || (exited_ && Process::find(pid_) == nullptr)) {
    return kerr(KError::NotFound);
  }
  return Process::kill(pid_, sig);
}

uint16_t PidFd::poll(uint16_t events) const {
  uint16_t re = 0;
  if ((events & DAVEOS_POLLIN) != 0 && exited_) {
    re |= DAVEOS_POLLIN;
  }
  if (exited_) {
    re |= DAVEOS_POLLHUP;
  }
  return re;
}

void PidFd::poll_subscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.add(&w);
}

void PidFd::poll_unsubscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.remove(&w);
}

uint32_t PidFd::mode() const { return VFS_S_IFCHR | 0600; }
