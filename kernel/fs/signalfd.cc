#include "signalfd.h"

#include "irqsave.h"
#include "poll.h"
#include "process.h"
#include "signal.h"
#include "thread.h"
#include "uaccess.h"
#include "vfs.h"
#include "vmm.h"

#include <new>
#include <stdint.h>

SignalFd* SignalFd::head_ = nullptr;

namespace {

struct DaveSignalFdInfo {
  uint32_t ssi_signo;
  int32_t ssi_errno;
  int32_t ssi_code;
  uint32_t ssi_pid;
  uint32_t ssi_uid;
  int32_t ssi_fd;
  uint32_t ssi_tid;
  uint32_t ssi_band;
  uint32_t ssi_overrun;
  uint32_t ssi_trapno;
  int32_t ssi_status;
  int32_t ssi_int;
  uint64_t ssi_ptr;
  uint64_t ssi_utime;
  uint64_t ssi_stime;
  uint64_t ssi_addr;
  uint16_t ssi_addr_lsb;
  uint16_t pad2;
  int32_t ssi_syscall;
  uint64_t ssi_call_addr;
  uint32_t ssi_arch;
  uint8_t pad[28];
};

static_assert(sizeof(DaveSignalFdInfo) == 128);

uint64_t process_pending(Process* p) {
  uint64_t bits = p != nullptr ? p->sig_pending : 0;
  if (p == nullptr) {
    return bits;
  }
  for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
    bits |= t->sig_pending;
  }
  return bits;
}

void consume_signal(Process* p, int sig) {
  if (p == nullptr || !daveos_sig_valid(sig)) {
    return;
  }
  const uint64_t bit = daveos_sig_bit(sig);
  p->sig_pending &= ~bit;
  for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
    t->sig_pending &= ~bit;
  }
}

}  // namespace

std::unique_ptr<SignalFd> SignalFd::create(uint64_t mask, uint32_t flags) {
  if ((flags & ~(DAVEOS_SFD_NONBLOCK | DAVEOS_SFD_CLOEXEC)) != 0) {
    return nullptr;
  }
  auto sfd = std::unique_ptr<SignalFd>(new (std::nothrow) SignalFd());
  if (!sfd) {
    return nullptr;
  }
  sfd->mask_ = mask;
  sfd->flags_ = flags;
  sfd->owner_ = Process::current;
  {
    IrqSave lock;
    sfd->next_ = head_;
    head_ = sfd.get();
  }
  return sfd;
}

SignalFd::~SignalFd() {
  Thread* reader = nullptr;
  PollWaiter* pollers = nullptr;
  {
    IrqSave lock;
    SignalFd** link = &head_;
    while (*link != nullptr) {
      if (*link == this) {
        *link = next_;
        break;
      }
      link = &(*link)->next_;
    }
    next_ = nullptr;
    if (reader_wait_ != nullptr) {
      reader = reader_wait_;
      reader_wait_ = nullptr;
      reader_proc_ = nullptr;
      reader_buf_ = 0;
      thread_complete_io(*reader, -1);
    }
    pollers = pollers_.take_all();
  }
  if (reader != nullptr) {
    scheduler.wake(*reader);
  }
  poll_wake_list(pollers);
}

void SignalFd::set_mask(uint64_t mask) {
  IrqSave lock;
  mask_ = mask;
}

int SignalFd::pending_signal_locked() const {
  const uint64_t bits = process_pending(owner_) & mask_;
  if (bits == 0) {
    return 0;
  }
  for (int sig = 1; sig < DAVEOS_NSIG; sig++) {
    if ((bits & daveos_sig_bit(sig)) != 0) {
      return sig;
    }
  }
  return 0;
}

void SignalFd::notify() {
  Thread* reader = nullptr;
  uintptr_t buf = 0;
  Process* proc = nullptr;
  int sig = 0;
  {
    IrqSave lock;
    pollers_.wake_all();
    if (reader_wait_ == nullptr) {
      return;
    }
    sig = pending_signal_locked();
    if (sig == 0) {
      return;
    }
    reader = reader_wait_;
    proc = reader_proc_;
    buf = reader_buf_;
    reader_wait_ = nullptr;
    reader_proc_ = nullptr;
    reader_buf_ = 0;
  }
  DaveSignalFdInfo info{};
  info.ssi_signo = static_cast<uint32_t>(sig);
  consume_signal(owner_, sig);
  Process* saved = Process::current;
  Process::current = proc;
  if (proc != nullptr && proc->as.root != nullptr) {
    proc->as.activate();
  }
  const bool ok = UAccess::copyout(buf, &info, sizeof(info)).has_value();
  Process::current = saved;
  if (saved != nullptr && saved->as.root != nullptr) {
    saved->as.activate();
  } else {
    AddrSpace::activate_kernel();
  }
  thread_complete_io(*reader, ok ? static_cast<int64_t>(sizeof(info))
                                 : int64_t{-1});
  scheduler.wake(*reader);
}

void SignalFd::notify_process(Process* p) {
  if (p == nullptr) {
    return;
  }
  SignalFd* list[16];
  int n = 0;
  {
    IrqSave lock;
    for (SignalFd* s = head_; s != nullptr && n < 16; s = s->next_) {
      if (s->owner_ == p) {
        list[n++] = s;
      }
    }
  }
  for (int i = 0; i < n; i++) {
    list[i]->notify();
  }
}

bool SignalFd::cancel_reader_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* self = static_cast<SignalFd*>(ctx);
  IrqSave lock;
  if (self->reader_wait_ != t) {
    return false;
  }
  self->reader_wait_ = nullptr;
  self->reader_proc_ = nullptr;
  self->reader_buf_ = 0;
  return true;
}

KResult<int64_t> SignalFd::read(uintptr_t user_buf, size_t len) {
  if (len < sizeof(DaveSignalFdInfo)) {
    return kerr_t<int64_t>(KError::Inval);
  }
  IrqSave lock;
  const int sig = pending_signal_locked();
  if (sig == 0) {
    if ((flags_ & DAVEOS_SFD_NONBLOCK) != 0 || io_nonblock_now() ||
        scheduler.current == nullptr || Process::current == nullptr) {
      return kerr_t<int64_t>(KError::Again);
    }
    if (reader_wait_ != nullptr) {
      return kerr_t<int64_t>(KError::Again);
    }
    reader_wait_ = scheduler.current;
    reader_proc_ = Process::current;
    reader_buf_ = user_buf;
    thread_arm_io_cancel(*scheduler.current, &SignalFd::cancel_reader_io, this);
    scheduler.current->state = THREAD_WAITING;
    return kerr_t<int64_t>(KError::IoBlock);
  }
  DaveSignalFdInfo info{};
  info.ssi_signo = static_cast<uint32_t>(sig);
  consume_signal(owner_ != nullptr ? owner_ : Process::current, sig);
  if (!UAccess::copyout(user_buf, &info, sizeof(info))) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return static_cast<int64_t>(sizeof(info));
}

uint16_t SignalFd::poll(uint16_t events) const {
  IrqSave lock;
  uint16_t rev = 0;
  if ((events & DAVEOS_POLLIN) != 0 && pending_signal_locked() != 0) {
    rev |= DAVEOS_POLLIN;
  }
  return rev;
}

void SignalFd::poll_subscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.add(&w);
}

void SignalFd::poll_unsubscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.remove(&w);
}

uint32_t SignalFd::mode() const { return VFS_S_IFCHR | 0600; }
