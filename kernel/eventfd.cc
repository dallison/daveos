#include "eventfd.h"

#include "irqsave.h"
#include "mutex.h"
#include "poll.h"
#include "process.h"
#include "thread.h"
#include "uaccess.h"
#include "vfs.h"
#include "vmm.h"

#include <new>

namespace {

constexpr uint64_t k_efd_max = ~uint64_t{0} - 1u;

void wake_one(Thread* t) {
  if (t != nullptr) {
    scheduler.wake(t);
  }
}

}  // namespace

std::unique_ptr<EventFd> EventFd::create(uint64_t initval, uint32_t flags) {
  if (initval > k_efd_max) {
    return nullptr;
  }
  if ((flags & ~(DAVEOS_EFD_SEMAPHORE | DAVEOS_EFD_NONBLOCK |
                 DAVEOS_EFD_CLOEXEC)) != 0) {
    return nullptr;
  }
  auto efd = std::unique_ptr<EventFd>(new (std::nothrow) EventFd());
  if (!efd) {
    return nullptr;
  }
  efd->count_ = initval;
  efd->flags_ = flags;
  return efd;
}

EventFd::~EventFd() {
  Thread* reader = nullptr;
  Thread* writer = nullptr;
  Thread* kreader = nullptr;
  PollWaiter* pollers = nullptr;
  {
    MutexGuard g(lock_);
    reader = take_reader_locked(-1);
    writer = take_writer_locked(-1);
    kreader = take_kernel_reader_locked();
    pollers = pollers_.take_all();
  }
  wake_one(reader);
  wake_one(writer);
  wake_one(kreader);
  poll_wake_list(pollers);
}

void EventFd::wake_pollers() {
  MutexGuard g(lock_);
  pollers_.wake_all();
}

void EventFd::poll_subscribe(PollWaiter* w) {
  MutexGuard g(lock_);
  pollers_.add(w);
}

void EventFd::poll_unsubscribe(PollWaiter* w) {
  MutexGuard g(lock_);
  pollers_.remove(w);
}

uint32_t EventFd::mode() const { return VFS_S_IFCHR | 0600; }

Thread* EventFd::take_reader_locked(int64_t result) {
  if (reader_wait_ == nullptr) {
    return nullptr;
  }
  Thread* t = reader_wait_;
  reader_wait_ = nullptr;
  reader_proc_ = nullptr;
  reader_buf_ = 0;
  thread_complete_io(t, result);
  return t;
}

Thread* EventFd::take_writer_locked(int64_t result) {
  if (writer_wait_ == nullptr) {
    return nullptr;
  }
  Thread* t = writer_wait_;
  writer_wait_ = nullptr;
  writer_proc_ = nullptr;
  writer_add_ = 0;
  thread_complete_io(t, result);
  return t;
}

bool EventFd::cancel_wait_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* self = static_cast<EventFd*>(ctx);
  MutexGuard g(self->lock_);
  uintptr_t tag = 0;
  {
    IrqSave irq;
    tag = t->io_cancel_tag;
  }
  if (tag == 0 && self->reader_wait_ == t) {
    self->reader_wait_ = nullptr;
    self->reader_proc_ = nullptr;
    self->reader_buf_ = 0;
    return true;
  }
  if (tag == 1 && self->writer_wait_ == t) {
    self->writer_wait_ = nullptr;
    self->writer_proc_ = nullptr;
    self->writer_add_ = 0;
    return true;
  }
  return false;
}

Thread* EventFd::take_kernel_reader_locked() {
  Thread* t = kernel_reader_wait_;
  kernel_reader_wait_ = nullptr;
  return t;
}

void EventFd::finish_reader(int64_t result) {
  Thread* t = nullptr;
  {
    MutexGuard g(lock_);
    t = take_reader_locked(result);
  }
  wake_one(t);
}

void EventFd::finish_writer(int64_t result) {
  Thread* t = nullptr;
  {
    MutexGuard g(lock_);
    t = take_writer_locked(result);
  }
  wake_one(t);
}

void EventFd::try_wake_reader() {
  if (reader_wait_ == nullptr || count_ == 0) {
    return;
  }
  uint64_t value;
  if ((flags_ & DAVEOS_EFD_SEMAPHORE) != 0) {
    value = 1;
    count_--;
  } else {
    value = count_;
    count_ = 0;
  }
  Process* saved = Process::current;
  Process::current = reader_proc_;
  if (reader_proc_ != nullptr && reader_proc_->as.root != nullptr) {
    reader_proc_->as.activate();
  }
  uintptr_t buf = reader_buf_;
  Thread* t = take_reader_locked(0); /* x0 set below after copy */
  bool ok = UAccess::copyout(buf, &value, sizeof(value)).has_value();
  Process::current = saved;
  if (saved != nullptr && saved->as.root != nullptr) {
    saved->as.activate();
  } else {
    AddrSpace::activate_kernel();
  }
  if (t != nullptr) {
    thread_complete_io(
        t, ok ? static_cast<int64_t>(sizeof(value)) : int64_t{-1});
  }
  wake_one(t);
  if (t == nullptr && count_ > 0) {
    wake_one(take_kernel_reader_locked());
  }
  try_wake_writer();
}

void EventFd::try_wake_writer() {
  if (writer_wait_ == nullptr) {
    return;
  }
  if (count_ > k_efd_max - writer_add_) {
    return; /* still full */
  }
  count_ += writer_add_;
  Thread* t = take_writer_locked(static_cast<int64_t>(sizeof(uint64_t)));
  wake_one(t);
  try_wake_reader();
}

KResult<int64_t> EventFd::read(uintptr_t user_buf, size_t len) {
  if (len < sizeof(uint64_t)) {
    return kerr_t<int64_t>(KError::Inval);
  }
  bool notify = false;
  KResult<int64_t> result = int64_t{0};
  {
    MutexGuard g(lock_);
    if (count_ == 0) {
      if ((flags_ & DAVEOS_EFD_NONBLOCK) != 0) {
        return kerr_t<int64_t>(KError::Again);
      }
      if (reader_wait_ != nullptr || io_nonblock_now() || scheduler.current == nullptr ||
          Process::current == nullptr) {
        return kerr_t<int64_t>(KError::Again);
      }
      reader_wait_ = scheduler.current;
      reader_proc_ = Process::current;
      reader_buf_ = user_buf;
      thread_arm_io_cancel(scheduler.current, &EventFd::cancel_wait_io, this,
                           0);
      scheduler.current->state = THREAD_WAITING;
      return kerr_t<int64_t>(KError::IoBlock);
    }

    uint64_t value;
    if ((flags_ & DAVEOS_EFD_SEMAPHORE) != 0) {
      value = 1;
      count_--;
    } else {
      value = count_;
      count_ = 0;
    }
    if (!UAccess::copyout(user_buf, &value, sizeof(value))) {
      /* Roll back so the event is not lost on a bad user buffer. */
      count_ += value;
      return kerr_t<int64_t>(KError::Fault);
    }
    try_wake_writer();
    notify = true;
    result = static_cast<int64_t>(sizeof(value));
  }
  if (notify) {
    wake_pollers();
  }
  return result;
}

KResult<int64_t> EventFd::write(uintptr_t user_buf, size_t len) {
  if (len < sizeof(uint64_t)) {
    return kerr_t<int64_t>(KError::Inval);
  }
  uint64_t add = 0;
  if (!UAccess::copyin(&add, user_buf, sizeof(add))) {
    return kerr_t<int64_t>(KError::Fault);
  }
  if (add == ~uint64_t{0}) {
    return kerr_t<int64_t>(KError::Inval);
  }

  bool notify = false;
  KResult<int64_t> result = int64_t{0};
  {
    MutexGuard g(lock_);
    if (count_ > k_efd_max - add) {
      if ((flags_ & DAVEOS_EFD_NONBLOCK) != 0) {
        return kerr_t<int64_t>(KError::Again);
      }
      if (writer_wait_ != nullptr || io_nonblock_now() || scheduler.current == nullptr ||
          Process::current == nullptr) {
        return kerr_t<int64_t>(KError::Again);
      }
      writer_wait_ = scheduler.current;
      writer_proc_ = Process::current;
      writer_add_ = add;
      thread_arm_io_cancel(scheduler.current, &EventFd::cancel_wait_io, this,
                           1);
      scheduler.current->state = THREAD_WAITING;
      return kerr_t<int64_t>(KError::IoBlock);
    }
    count_ += add;
    try_wake_reader();
    notify = true;
    result = static_cast<int64_t>(sizeof(add));
  }
  if (notify) {
    wake_pollers();
  }
  return result;
}

uint16_t EventFd::poll(uint16_t events) const {
  MutexGuard g(lock_);
  uint16_t rev = 0;
  if ((events & DAVEOS_POLLIN) != 0 && count_ > 0) {
    rev |= DAVEOS_POLLIN;
  }
  /*
   * Do not report POLLOUT. Linux eventfd is writable until saturated, so
   * POLLOUT is almost always set and a Wait(..., POLLOUT) on a trigger
   * eventfd busy-loops the coroutine epoll scheduler. Trigger/wake paths
   * use POLLIN only.
   */
  (void)events;
  return rev;
}

KStatus EventFd::try_add(uint64_t n) {
  if (n == ~uint64_t{0}) {
    return kerr(KError::Inval);
  }
  bool notify = false;
  Thread* kreader = nullptr;
  {
    MutexGuard g(lock_);
    if (count_ > k_efd_max - n) {
      return kerr(KError::Again);
    }
    count_ += n;
    try_wake_reader();
    if (count_ > 0) {
      kreader = take_kernel_reader_locked();
    }
    notify = true;
  }
  wake_one(kreader);
  if (notify) {
    wake_pollers();
  }
  return kok();
}

KStatus EventFd::add(uint64_t n) {
  if (n == ~uint64_t{0}) {
    return kerr(KError::Inval);
  }
  bool notify = false;
  Thread* kreader = nullptr;
  {
    MutexGuard g(lock_);
    if (count_ > k_efd_max - n) {
      if ((flags_ & DAVEOS_EFD_NONBLOCK) != 0) {
        return kerr(KError::Again);
      }
      /* Kernel threads have no Process::current; do not park them. */
      if (writer_wait_ != nullptr || io_nonblock_now() || scheduler.current == nullptr ||
          Process::current == nullptr) {
        return kerr(KError::Again);
      }
      writer_wait_ = scheduler.current;
      writer_proc_ = Process::current;
      writer_add_ = n;
      thread_arm_io_cancel(scheduler.current, &EventFd::cancel_wait_io, this,
                           1);
      scheduler.current->state = THREAD_WAITING;
      return kerr(KError::IoBlock);
    }
    count_ += n;
    try_wake_reader();
    if (count_ > 0) {
      kreader = take_kernel_reader_locked();
    }
    notify = true;
  }
  wake_one(kreader);
  if (notify) {
    wake_pollers();
  }
  return kok();
}

KResult<uint64_t> EventFd::try_read() {
  uint64_t value = 0;
  {
    MutexGuard g(lock_);
    if (count_ == 0) {
      return kerr_t<uint64_t>(KError::Again);
    }
    if ((flags_ & DAVEOS_EFD_SEMAPHORE) != 0) {
      value = 1;
      count_--;
    } else {
      value = count_;
      count_ = 0;
    }
    try_wake_writer();
  }
  wake_pollers();
  return value;
}

KResult<uint64_t> EventFd::wait_read() {
  Thread* self = scheduler.current;
  if (self == nullptr) {
    return kerr_t<uint64_t>(KError::Inval);
  }
  for (;;) {
    if (auto got = try_read(); got) {
      return got;
    }

    {
      MutexGuard g(lock_);
      if (count_ != 0) {
        continue; /* lost race with add; retry try_read */
      }
      if (kernel_reader_wait_ != nullptr && kernel_reader_wait_ != self) {
        return kerr_t<uint64_t>(KError::Again);
      }
      kernel_reader_wait_ = self;
    }

    /*
     * Park like Subspace Server::call: IRQs masked from WAITING through
     * thread_block so a tick cannot preempt a half-saved frame. try_lock
     * rechecks for an early wake after arming WAITING.
     */
    {
      IrqSave irq;
      self->state = THREAD_WAITING;
      if (lock_.try_lock()) {
        if (count_ != 0 || kernel_reader_wait_ != self) {
          if (kernel_reader_wait_ == self) {
            kernel_reader_wait_ = nullptr;
          }
          if (self->state == THREAD_WAITING) {
            self->state = THREAD_RUNNING;
          }
          lock_.unlock();
          continue;
        }
        lock_.unlock();
      }
      thread_block();
    }
  }
}

uint64_t EventFd::count() const {
  MutexGuard g(lock_);
  return count_;
}
