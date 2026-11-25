#include "eventfd.h"

#include "irqsave.h"
#include "poll.h"
#include "process.h"
#include "thread.h"
#include "uaccess.h"
#include "vmm.h"

#include <new>

namespace {

constexpr uint64_t k_efd_max = ~uint64_t{0} - 1u;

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
  {
    IrqSave lock;
    if (reader_wait_ != nullptr) {
      reader = reader_wait_;
      reader_wait_ = nullptr;
      reader_proc_ = nullptr;
      reader_buf_ = 0;
      if (reader->sp != nullptr) {
        reader->sp->x[0] = static_cast<uint64_t>(-1);
      }
    }
    if (writer_wait_ != nullptr) {
      writer = writer_wait_;
      writer_wait_ = nullptr;
      writer_proc_ = nullptr;
      writer_add_ = 0;
      if (writer->sp != nullptr) {
        writer->sp->x[0] = static_cast<uint64_t>(-1);
      }
    }
  }
  if (reader != nullptr) {
    scheduler.wake(reader);
  }
  if (writer != nullptr) {
    scheduler.wake(writer);
  }
}

void EventFd::finish_reader(int64_t result) {
  Thread* t = nullptr;
  {
    IrqSave lock;
    if (reader_wait_ == nullptr) {
      return;
    }
    t = reader_wait_;
    reader_wait_ = nullptr;
    reader_proc_ = nullptr;
    reader_buf_ = 0;
    if (t->sp != nullptr) {
      t->sp->x[0] = static_cast<uint64_t>(result);
    }
  }
  scheduler.wake(t);
}

void EventFd::finish_writer(int64_t result) {
  Thread* t = nullptr;
  {
    IrqSave lock;
    if (writer_wait_ == nullptr) {
      return;
    }
    t = writer_wait_;
    writer_wait_ = nullptr;
    writer_proc_ = nullptr;
    writer_add_ = 0;
    if (t->sp != nullptr) {
      t->sp->x[0] = static_cast<uint64_t>(result);
    }
  }
  scheduler.wake(t);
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
  if (reader_proc_ != nullptr && reader_proc_->as.l1 != nullptr) {
    reader_proc_->as.activate();
  }
  uintptr_t buf = reader_buf_;
  Thread* t = reader_wait_;
  reader_wait_ = nullptr;
  reader_proc_ = nullptr;
  reader_buf_ = 0;
  bool ok = UAccess::copyout(buf, &value, sizeof(value)).has_value();
  Process::current = saved;
  if (saved != nullptr && saved->as.l1 != nullptr) {
    saved->as.activate();
  } else {
    AddrSpace::activate_kernel();
  }
  if (t->sp != nullptr) {
    t->sp->x[0] = ok ? static_cast<uint64_t>(sizeof(value))
                     : static_cast<uint64_t>(-1);
  }
  scheduler.wake(t);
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
  finish_writer(static_cast<int64_t>(sizeof(uint64_t)));
  try_wake_reader();
}

KResult<int64_t> EventFd::read(uintptr_t user_buf, size_t len) {
  if (len < sizeof(uint64_t)) {
    return kerr_t<int64_t>(KError::Inval);
  }
  IrqSave lock;
  if (count_ == 0) {
    if ((flags_ & DAVEOS_EFD_NONBLOCK) != 0) {
      return kerr_t<int64_t>(KError::Again);
    }
    if (reader_wait_ != nullptr || scheduler.current == nullptr ||
        Process::current == nullptr) {
      return kerr_t<int64_t>(KError::Again);
    }
    reader_wait_ = scheduler.current;
    reader_proc_ = Process::current;
    reader_buf_ = user_buf;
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
  return static_cast<int64_t>(sizeof(value));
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

  IrqSave lock;
  if (count_ > k_efd_max - add) {
    if ((flags_ & DAVEOS_EFD_NONBLOCK) != 0) {
      return kerr_t<int64_t>(KError::Again);
    }
    if (writer_wait_ != nullptr || scheduler.current == nullptr ||
        Process::current == nullptr) {
      return kerr_t<int64_t>(KError::Again);
    }
    writer_wait_ = scheduler.current;
    writer_proc_ = Process::current;
    writer_add_ = add;
    scheduler.current->state = THREAD_WAITING;
    return kerr_t<int64_t>(KError::IoBlock);
  }
  count_ += add;
  try_wake_reader();
  return static_cast<int64_t>(sizeof(add));
}

uint16_t EventFd::poll(uint16_t events) const {
  IrqSave lock;
  uint16_t rev = 0;
  if ((events & DAVEOS_POLLIN) != 0 && count_ > 0) {
    rev |= DAVEOS_POLLIN;
  }
  if ((events & DAVEOS_POLLOUT) != 0 && count_ < k_efd_max) {
    rev |= DAVEOS_POLLOUT;
  }
  return rev;
}
