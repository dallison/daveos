#include "timerfd.h"

#include "irqsave.h"
#include "poll.h"
#include "process.h"
#include "thread.h"
#include "timer.h"
#include "uaccess.h"
#include "vfs.h"
#include "vmm.h"

#include <new>

TimerFd* TimerFd::armed_head_ = nullptr;

namespace {

constexpr uint64_t k_ns_per_sec = 1000000000ull;

bool timespec_valid(const DaveTimespec& ts) {
  return ts.tv_sec >= 0 && ts.tv_nsec >= 0 && ts.tv_nsec < 1000000000;
}

bool itimerspec_valid(const DaveItimerspec& its) {
  return timespec_valid(its.it_interval) && timespec_valid(its.it_value);
}

uint64_t timespec_to_ns(const DaveTimespec& ts) {
  return static_cast<uint64_t>(ts.tv_sec) * k_ns_per_sec +
         static_cast<uint64_t>(ts.tv_nsec);
}

void ns_to_timespec(uint64_t ns, DaveTimespec* out) {
  out->tv_sec = static_cast<int64_t>(ns / k_ns_per_sec);
  out->tv_nsec = static_cast<int64_t>(ns % k_ns_per_sec);
}

}  // namespace

std::unique_ptr<TimerFd> TimerFd::create(int clockid, uint32_t flags) {
  if (clockid != DAVEOS_CLOCK_MONOTONIC && clockid != DAVEOS_CLOCK_REALTIME) {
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
  tfd->clockid_ = clockid;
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
      thread_complete_io(*waiter, -1);
    }
    pollers = pollers_.take_all();
  }
  if (waiter != nullptr) {
    scheduler.wake(*waiter);
  }
  poll_wake_list(pollers);
  timer.reprogram();
}

void TimerFd::wake_pollers_locked() {
  pollers_.wake_all();
}

uint32_t TimerFd::mode() const { return VFS_S_IFCHR | 0600; }

void TimerFd::poll_subscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.add(&w);
}

void TimerFd::poll_unsubscribe(PollWaiter& w) {
  IrqSave lock;
  pollers_.remove(&w);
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
  next_ns_ = 0;
}

uint64_t TimerFd::next_deadline_ns() {
  IrqSave lock;
  uint64_t soonest = UINT64_MAX;
  for (TimerFd* t = armed_head_; t != nullptr; t = t->armed_next_) {
    if (t->next_ns_ != 0 && t->next_ns_ < soonest) {
      soonest = t->next_ns_;
    }
  }
  return soonest;
}

void TimerFd::fill_itimerspec(DaveItimerspec* out, uint64_t now_mono_ns) const {
  ns_to_timespec(interval_ns_, &out->it_interval);
  if (next_ns_ == 0 || next_ns_ <= now_mono_ns) {
    out->it_value.tv_sec = 0;
    out->it_value.tv_nsec = 0;
  } else {
    ns_to_timespec(next_ns_ - now_mono_ns, &out->it_value);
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
    thread_complete_io(*t, result);
  }
  scheduler.wake(*t);
}

bool TimerFd::cancel_reader_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* self = static_cast<TimerFd*>(ctx);
  IrqSave lock;
  if (self->reader_wait_ != t) {
    return false;
  }
  self->reader_wait_ = nullptr;
  self->reader_proc_ = nullptr;
  self->reader_buf_ = 0;
  return true;
}

void TimerFd::expire_one(uint64_t now_mono_ns) {
  if (interval_ns_ == 0) {
    expirations_++;
    next_ns_ = 0;
    disarm_locked();
  } else {
    while (next_ns_ != 0 && next_ns_ <= now_mono_ns) {
      expirations_++;
      next_ns_ += interval_ns_;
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
  if (reader_proc_ != nullptr && reader_proc_->as.root != nullptr) {
    reader_proc_->as.activate();
  }
  uintptr_t buf = reader_buf_;
  Thread* t = reader_wait_;
  reader_wait_ = nullptr;
  reader_proc_ = nullptr;
  reader_buf_ = 0;
  bool ok = UAccess::copyout(buf, &value, sizeof(value)).has_value();
  Process::current = saved;
  if (saved != nullptr && saved->as.root != nullptr) {
    saved->as.activate();
  } else {
    AddrSpace::activate_kernel();
  }
  if (!ok) {
    expirations_ += value;
  }
  thread_complete_io(*t, ok ? static_cast<int64_t>(sizeof(value)) : int64_t{-1});
  scheduler.wake(*t);
}

void TimerFd::on_time(uint64_t now_mono_ns) {
  IrqSave lock;
  TimerFd* t = armed_head_;
  while (t != nullptr) {
    TimerFd* next = t->armed_next_;
    if (t->next_ns_ != 0 && t->next_ns_ <= now_mono_ns) {
      t->expire_one(now_mono_ns);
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

  {
    IrqSave lock;
    uint64_t now_mono = timer.monotonic_ns();
    if (old_out != nullptr) {
      fill_itimerspec(old_out, now_mono);
    }

    disarm_locked();
    interval_ns_ = 0;
    next_ns_ = 0;

    if (neu.it_value.tv_sec == 0 && neu.it_value.tv_nsec == 0) {
      /* Disarmed — fall through to reprogram. */
    } else {
      bool absolute = (flags & DAVEOS_TFD_TIMER_ABSTIME) != 0;
      uint64_t value_ns = timespec_to_ns(neu.it_value);
      if (absolute) {
        if (clockid_ == DAVEOS_CLOCK_REALTIME) {
          /* Convert realtime absolute → monotonic deadline. */
          uint64_t rt = timer.realtime_ns();
          uint64_t mono = now_mono;
          if (value_ns <= rt) {
            next_ns_ = mono; /* already due */
          } else {
            next_ns_ = mono + (value_ns - rt);
          }
        } else {
          next_ns_ = value_ns == 0 ? 1 : value_ns;
        }
      } else {
        next_ns_ = now_mono + (value_ns == 0 ? 1 : value_ns);
      }

      if (neu.it_interval.tv_sec != 0 || neu.it_interval.tv_nsec != 0) {
        uint64_t iv = timespec_to_ns(neu.it_interval);
        interval_ns_ = iv == 0 ? 1 : iv;
      }
      arm_locked();
      if (next_ns_ <= now_mono) {
        expire_one(now_mono);
      }
    }
  }
  timer.reprogram();
  return kok();
}

KStatus TimerFd::gettime(DaveItimerspec* out) const {
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  IrqSave lock;
  fill_itimerspec(out, timer.monotonic_ns());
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
    if (reader_wait_ != nullptr || io_nonblock_now() || scheduler.current == nullptr ||
        Process::current == nullptr) {
      return kerr_t<int64_t>(KError::Again);
    }
    reader_wait_ = scheduler.current;
    reader_proc_ = Process::current;
    reader_buf_ = user_buf;
    thread_arm_io_cancel(*scheduler.current, &TimerFd::cancel_reader_io, this);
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
