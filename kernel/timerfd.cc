#include "timerfd.h"

#include "irqsave.h"
#include "poll.h"
#include "process.h"
#include "thread.h"
#include "uaccess.h"
#include "vfs.h"
#include "vmm.h"

#include <new>

/* Must match Timer / sleep conversion: 100 Hz → 10 ms per tick. */
#define TFD_HZ 100u

TimerFd* TimerFd::armed_head_ = nullptr;

namespace {

bool timespec_valid(const DaveTimespec& ts) {
  return ts.tv_sec >= 0 && ts.tv_nsec >= 0 && ts.tv_nsec < 1000000000;
}

bool itimerspec_valid(const DaveItimerspec& its) {
  return timespec_valid(its.it_interval) && timespec_valid(its.it_value);
}

}  // namespace

std::unique_ptr<TimerFd> TimerFd::create(int clockid, uint32_t flags) {
  if (clockid != DAVEOS_CLOCK_MONOTONIC) {
    return nullptr;
  }
  if ((flags & ~(DAVEOS_TFD_NONBLOCK | DAVEOS_TFD_CLOEXEC)) != 0) {
    return nullptr;
  }
  auto tfd = std::unique_ptr<TimerFd>(new (std::nothrow) TimerFd());
  if (!tfd) {
    return nullptr;
  }
  tfd->flags_ = flags;
  return tfd;
}

TimerFd::~TimerFd() {
  Thread* waiter = nullptr;
  PollWaiter* pollers = nullptr;
  {
    IrqSave lock;
    disarm_locked();
    if (reader_wait_ != nullptr) {
      waiter = reader_wait_;
      reader_wait_ = nullptr;
      reader_proc_ = nullptr;
      reader_buf_ = 0;
      if (waiter->sp != nullptr) {
        waiter->sp->x[0] = static_cast<uint64_t>(-1);
      }
    }
    pollers = pollers_.take_all();
  }
  if (waiter != nullptr) {
    scheduler.wake(waiter);
  }
  poll_wake_list(pollers);
}

void TimerFd::wake_pollers_locked() {
  /* Caller holds IrqSave; scheduler.wake nests IrqSave safely. */
  pollers_.wake_all();
}

uint32_t TimerFd::mode() const { return VFS_S_IFCHR | 0600; }

void TimerFd::poll_subscribe(PollWaiter* w) {
  IrqSave lock;
  pollers_.add(w);
}

void TimerFd::poll_unsubscribe(PollWaiter* w) {
  IrqSave lock;
  pollers_.remove(w);
}

void TimerFd::arm_locked() {
  if (armed_) {
    return;
  }
  armed_next_ = armed_head_;
  armed_head_ = this;
  armed_ = true;
}

void TimerFd::disarm_locked() {
  if (!armed_) {
    return;
  }
  TimerFd** link = &armed_head_;
  while (*link != nullptr) {
    if (*link == this) {
      *link = armed_next_;
      break;
    }
    link = &(*link)->armed_next_;
  }
  armed_next_ = nullptr;
  armed_ = false;
  next_tick_ = 0;
}

uint64_t TimerFd::ticks_until(const DaveTimespec& ts, uint32_t now,
                              bool absolute) const {
  uint64_t want = static_cast<uint64_t>(ts.tv_sec) * TFD_HZ;
  want += static_cast<uint64_t>(ts.tv_nsec) / (1000000000u / TFD_HZ);
  if (want == 0 && (ts.tv_sec != 0 || ts.tv_nsec != 0)) {
    want = 1;
  }
  if (!absolute) {
    return now + want;
  }
  if (want <= now) {
    return now; /* already due */
  }
  return want;
}

void TimerFd::fill_itimerspec(DaveItimerspec* out, uint32_t now) const {
  out->it_interval.tv_sec =
      static_cast<int64_t>(interval_ticks_ / TFD_HZ);
  out->it_interval.tv_nsec = static_cast<int64_t>(
      (interval_ticks_ % TFD_HZ) * (1000000000u / TFD_HZ));
  if (next_tick_ == 0 || next_tick_ <= now) {
    out->it_value.tv_sec = 0;
    out->it_value.tv_nsec = 0;
  } else {
    uint64_t left = next_tick_ - now;
    out->it_value.tv_sec = static_cast<int64_t>(left / TFD_HZ);
    out->it_value.tv_nsec = static_cast<int64_t>(
        (left % TFD_HZ) * (1000000000u / TFD_HZ));
  }
}

void TimerFd::finish_reader(int64_t result) {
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

void TimerFd::expire_one(uint32_t now_ticks) {
  if (interval_ticks_ == 0) {
    expirations_++;
    next_tick_ = 0;
    disarm_locked();
  } else {
    /* Catch up if we missed ticks. */
    while (next_tick_ != 0 && next_tick_ <= now_ticks) {
      expirations_++;
      next_tick_ += interval_ticks_;
    }
  }

  wake_pollers_locked();

  if (reader_wait_ == nullptr || expirations_ == 0) {
    return;
  }

  uint64_t value = expirations_;
  expirations_ = 0;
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
  if (!ok) {
    expirations_ += value;
  }
  if (t->sp != nullptr) {
    t->sp->x[0] = ok ? static_cast<uint64_t>(sizeof(value))
                     : static_cast<uint64_t>(-1);
  }
  scheduler.wake(t);
}

void TimerFd::on_tick(uint32_t now_ticks) {
  IrqSave lock;
  TimerFd* t = armed_head_;
  while (t != nullptr) {
    TimerFd* next = t->armed_next_;
    if (t->next_tick_ != 0 && t->next_tick_ <= now_ticks) {
      t->expire_one(now_ticks);
    }
    t = next;
  }
}

KStatus TimerFd::settime(int flags, const DaveItimerspec& neu,
                         DaveItimerspec* old_out) {
  if ((flags & ~DAVEOS_TFD_TIMER_ABSTIME) != 0) {
    return kerr(KError::Inval);
  }
  if (!itimerspec_valid(neu)) {
    return kerr(KError::Inval);
  }

  IrqSave lock;
  uint32_t now = scheduler.ticks;
  if (old_out != nullptr) {
    fill_itimerspec(old_out, now);
  }

  disarm_locked();
  interval_ticks_ = 0;
  next_tick_ = 0;

  if (neu.it_value.tv_sec == 0 && neu.it_value.tv_nsec == 0) {
    return kok(); /* disarmed */
  }

  bool absolute = (flags & DAVEOS_TFD_TIMER_ABSTIME) != 0;
  next_tick_ = ticks_until(neu.it_value, now, absolute);
  if (neu.it_interval.tv_sec != 0 || neu.it_interval.tv_nsec != 0) {
    uint64_t iv = static_cast<uint64_t>(neu.it_interval.tv_sec) * TFD_HZ;
    iv += static_cast<uint64_t>(neu.it_interval.tv_nsec) /
          (1000000000u / TFD_HZ);
    if (iv == 0) {
      iv = 1;
    }
    interval_ticks_ = iv;
  }
  arm_locked();
  if (next_tick_ <= now) {
    expire_one(now);
  }
  return kok();
}

KStatus TimerFd::gettime(DaveItimerspec* out) const {
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  IrqSave lock;
  fill_itimerspec(out, scheduler.ticks);
  return kok();
}

KResult<int64_t> TimerFd::read(uintptr_t user_buf, size_t len) {
  if (len < sizeof(uint64_t)) {
    return kerr_t<int64_t>(KError::Inval);
  }
  IrqSave lock;
  if (expirations_ == 0) {
    if ((flags_ & DAVEOS_TFD_NONBLOCK) != 0) {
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
  uint64_t value = expirations_;
  expirations_ = 0;
  if (!UAccess::copyout(user_buf, &value, sizeof(value))) {
    expirations_ = value;
    return kerr_t<int64_t>(KError::Fault);
  }
  return static_cast<int64_t>(sizeof(value));
}

uint16_t TimerFd::poll(uint16_t events) const {
  IrqSave lock;
  uint16_t rev = 0;
  if ((events & DAVEOS_POLLIN) != 0 && expirations_ > 0) {
    rev |= DAVEOS_POLLIN;
  }
  return rev;
}
