#include "process.h"

#include "irqsave.h"
#include "sched.h"
#include "timer.h"
#include "timerfd.h"
#include "uaccess.h"

#include <stdint.h>
#include <string.h>

namespace {

constexpr int kItimerReal = 0;
constexpr int kItimerVirtual = 1;
constexpr int kItimerProf = 2;
constexpr int kSigevSignal = 0;
constexpr int kSigevNone = 1;
constexpr int kSigevThread = 2;
constexpr int kTimerAbstime = 1;
/* 100 Hz scheduler tick in nanoseconds (ITIMER_VIRTUAL / ITIMER_PROF). */
constexpr uint64_t kTickNs = 10000000;

struct DaveTimeval {
  int64_t tv_sec;
  int64_t tv_usec;
};

struct DaveItimerval {
  DaveTimeval it_interval;
  DaveTimeval it_value;
};

struct DaveSigevent {
  int64_t sigev_value;
  int32_t sigev_signo;
  int32_t sigev_notify;
};

bool sub_to_ns(int64_t sec, int64_t sub, int64_t sub_max, uint64_t* ns) {
  if (sec < 0 || sub < 0 || sub >= sub_max || sec > 100000000) {
    return false;
  }
  uint64_t scale = 1000000000ull / static_cast<uint64_t>(sub_max);
  *ns = static_cast<uint64_t>(sec) * 1000000000ull +
        static_cast<uint64_t>(sub) * scale;
  return true;
}

void ns_to_timeval(uint64_t ns, DaveTimeval* out) {
  out->tv_sec = static_cast<int64_t>(ns / 1000000000ull);
  out->tv_usec = static_cast<int64_t>((ns % 1000000000ull) / 1000ull);
}

void ns_to_timespec(uint64_t ns, DaveTimespec* out) {
  out->tv_sec = static_cast<int64_t>(ns / 1000000000ull);
  out->tv_nsec = static_cast<int64_t>(ns % 1000000000ull);
}

uint64_t remaining_ns(uint64_t next, uint64_t now) {
  if (next == 0 || next <= now) {
    return 0;
  }
  return next - now;
}

void arm_reprogram() { timer.reprogram(); }

}  // namespace

void Process::pend_coalesced(int sig) {
  if (!daveos_sig_valid(sig)) {
    return;
  }
  /* Bit only — no queue node and no RLIMIT_SIGPENDING charge. */
  sig_pending |= daveos_sig_bit(sig);
}

bool Process::pend_queued(int sig, int32_t value) {
  if (!daveos_sig_valid(sig)) {
    return false;
  }
  if (!sigpending_try_charge()) {
    return false;
  }
  auto node = std::unique_ptr<SigQueueNode>(new (std::nothrow) SigQueueNode{});
  if (!node) {
    sigpending_uncharge();
    return false;
  }
  node->value = value;
  SigQueueNode* raw = node.get();
  if (sig_q_tail_[sig] != nullptr) {
    sig_q_tail_[sig]->next = std::move(node);
  } else {
    sig_q_head_[sig] = std::move(node);
  }
  sig_q_tail_[sig] = raw;
  sig_queued_++;
  sig_pending |= daveos_sig_bit(sig);
  return true;
}

bool Process::take_one(Thread* t, int sig, int32_t* value) {
  if (!daveos_sig_valid(sig) || value == nullptr) {
    return false;
  }
  if (sig_q_head_[sig]) {
    *value = sig_q_head_[sig]->value;
    sig_q_head_[sig] = std::move(sig_q_head_[sig]->next);
    if (!sig_q_head_[sig]) {
      sig_q_tail_[sig] = nullptr;
      sig_pending &= ~daveos_sig_bit(sig);
    }
    if (sig_queued_ > 0) {
      sig_queued_--;
    }
    sigpending_uncharge();
    return true;
  }
  uint64_t bit = daveos_sig_bit(sig);
  if (t != nullptr && (t->sig_pending & bit) != 0) {
    t->sig_pending &= ~bit;
    *value = 0;
    return true;
  }
  if ((sig_pending & bit) != 0) {
    sig_pending &= ~bit;
    *value = 0;
    return true;
  }
  return false;
}

void Process::clear_sig_queue(int sig) {
  if (!daveos_sig_valid(sig)) {
    return;
  }
  while (sig_q_head_[sig]) {
    sig_q_head_[sig] = std::move(sig_q_head_[sig]->next);
    if (sig_queued_ > 0) {
      sig_queued_--;
    }
    sigpending_uncharge();
  }
  sig_q_tail_[sig] = nullptr;
  sig_pending &= ~daveos_sig_bit(sig);
}

void Process::clear_sig_queues() {
  for (int sig = 1; sig < DAVEOS_NSIG; sig++) {
    clear_sig_queue(sig);
  }
}

int Process::poll_sigwait(uint64_t watch, int32_t* value) {
  if (value == nullptr || scheduler.current == nullptr) {
    return 0;
  }
  Thread* self = scheduler.current;
  uint64_t pend = sig_pending | self->sig_pending;
  pend &= watch;
  for (int sig = 1; sig < DAVEOS_NSIG; sig++) {
    if ((pend & daveos_sig_bit(sig)) == 0) {
      continue;
    }
    if (take_one(self, sig, value)) {
      return sig;
    }
  }
  return 0;
}

void Process::begin_sigsuspend(uint64_t mask) {
  Thread* self = scheduler.current;
  if (self == nullptr) {
    return;
  }
  self->sigsuspend_old = self->sig_mask;
  self->sigsuspend_active = true;
  self->sig_mask = daveos_sig_mask_sanitize(mask);
  if ((self->uflags & THREAD_UF_MAIN) != 0) {
    sig_mask = self->sig_mask;
  }
}

void Process::clear_timers() {
  it_real_next_ns_ = 0;
  it_real_interval_ns_ = 0;
  it_virt_remain_ns_ = 0;
  it_virt_interval_ns_ = 0;
  it_prof_remain_ns_ = 0;
  it_prof_interval_ns_ = 0;
  for (size_t i = 0; i < ptimers_.size(); i++) {
    if (ptimers_[i].used) {
      ptimers_[i] = PosixTimer{};
      if (posix_timer_count_ > 0) {
        posix_timer_count_--;
      }
      sigpending_uncharge();
    }
  }
}

void Process::tick_itimers(bool from_el0) {
  /* ITIMER_VIRTUAL counts user (EL0) CPU time only; ITIMER_PROF counts every
   * tick this process is on-CPU. The signals are pended on the running thread
   * and delivered on the next return to EL0 (never from the wall-clock IRQ). */
  if (from_el0 && it_virt_remain_ns_ != 0) {
    if (it_virt_remain_ns_ <= kTickNs) {
      pend_coalesced(DAVEOS_SIGVTALRM);
      it_virt_remain_ns_ = it_virt_interval_ns_;
    } else {
      it_virt_remain_ns_ -= kTickNs;
    }
  }
  if (it_prof_remain_ns_ != 0) {
    if (it_prof_remain_ns_ <= kTickNs) {
      pend_coalesced(DAVEOS_SIGPROF);
      it_prof_remain_ns_ = it_prof_interval_ns_;
    } else {
      it_prof_remain_ns_ -= kTickNs;
    }
  }
}

KStatus Process::setitimer(int which, uintptr_t neu_uaddr, uintptr_t old_uaddr) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE) {
    return kerr(KError::Inval);
  }
  if (which != kItimerReal && which != kItimerVirtual && which != kItimerProf) {
    return kerr(KError::Inval);
  }
  uint64_t now = timer.monotonic_ns();
  /* ITIMER_VIRTUAL / ITIMER_PROF track a remaining countdown, not a deadline. */
  uint64_t* remain = which == kItimerVirtual  ? &p->it_virt_remain_ns_
                     : which == kItimerProf   ? &p->it_prof_remain_ns_
                                              : nullptr;
  uint64_t* interval_slot = which == kItimerVirtual ? &p->it_virt_interval_ns_
                            : which == kItimerProf  ? &p->it_prof_interval_ns_
                                                    : &p->it_real_interval_ns_;
  if (old_uaddr != 0) {
    DaveItimerval old{};
    ns_to_timeval(*interval_slot, &old.it_interval);
    ns_to_timeval(remain != nullptr ? *remain
                                    : remaining_ns(p->it_real_next_ns_, now),
                  &old.it_value);
    if (!UAccess::copyout(old_uaddr, &old, sizeof(old))) {
      return kerr(KError::Fault);
    }
  }
  if (neu_uaddr == 0) {
    return kok();
  }
  DaveItimerval neu{};
  if (!UAccess::copyin(&neu, neu_uaddr, sizeof(neu))) {
    return kerr(KError::Fault);
  }
  uint64_t interval = 0;
  uint64_t value = 0;
  if (!sub_to_ns(neu.it_interval.tv_sec, neu.it_interval.tv_usec, 1000000,
                 &interval) ||
      !sub_to_ns(neu.it_value.tv_sec, neu.it_value.tv_usec, 1000000, &value)) {
    return kerr(KError::Inval);
  }
  *interval_slot = interval;
  if (remain != nullptr) {
    *remain = value; /* 0 disarms; the scheduler tick counts it down */
  } else {
    p->it_real_next_ns_ = value == 0 ? 0 : now + value;
    arm_reprogram();
  }
  return kok();
}

KStatus Process::getitimer(int which, uintptr_t cur_uaddr) {
  if (which != kItimerReal && which != kItimerVirtual && which != kItimerProf) {
    return kerr(KError::Inval);
  }
  return setitimer(which, 0, cur_uaddr);
}

KStatus Process::timer_create(int clockid, uintptr_t sev_uaddr,
                              uintptr_t id_uaddr) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE || id_uaddr == 0) {
    return kerr(KError::Inval);
  }
  if (clockid != DAVEOS_CLOCK_REALTIME && clockid != DAVEOS_CLOCK_MONOTONIC) {
    return kerr(KError::Inval);
  }
  int sig = DAVEOS_SIGALRM;
  int32_t value = 0;
  int notify = kSigevSignal;
  if (sev_uaddr != 0) {
    DaveSigevent sev{};
    if (!UAccess::copyin(&sev, sev_uaddr, sizeof(sev))) {
      return kerr(KError::Fault);
    }
    notify = sev.sigev_notify;
    sig = sev.sigev_signo;
    value = static_cast<int32_t>(sev.sigev_value);
  }
  if (notify == kSigevThread) {
    return kerr(KError::Notsup);
  }
  if (notify != kSigevNone && notify != kSigevSignal) {
    return kerr(KError::Inval);
  }
  if (notify == kSigevSignal &&
      (!daveos_sig_valid(sig) || daveos_sig_uncatchable(sig))) {
    return kerr(KError::Inval);
  }
  if (!p->sigpending_try_charge()) {
    return kerr(KError::Again);
  }
  int id = -1;
  for (size_t i = 0; i < p->ptimers_.size(); i++) {
    if (!p->ptimers_[i].used) {
      id = static_cast<int>(i);
      break;
    }
  }
  if (id < 0) {
    if (p->ptimers_.size() >= static_cast<size_t>(kPosixTimerMax)) {
      p->sigpending_uncharge();
      return kerr(KError::Again);
    }
    p->ptimers_.push_back(PosixTimer{});
    id = static_cast<int>(p->ptimers_.size() - 1);
  }
  PosixTimer tm{};
  tm.used = true;
  tm.clock = clockid;
  tm.sig = notify == kSigevSignal ? sig : 0;
  tm.value = value;
  p->ptimers_[static_cast<size_t>(id)] = tm;
  p->posix_timer_count_++;
  int32_t out = id;
  if (!UAccess::copyout(id_uaddr, &out, sizeof(out))) {
    p->ptimers_[static_cast<size_t>(id)] = PosixTimer{};
    if (p->posix_timer_count_ > 0) {
      p->posix_timer_count_--;
    }
    p->sigpending_uncharge();
    return kerr(KError::Fault);
  }
  return kok();
}

int64_t Process::timer_getoverrun(int id) {
  Process* p = current;
  if (p == nullptr || id < 0 ||
      static_cast<size_t>(id) >= p->ptimers_.size() ||
      !p->ptimers_[static_cast<size_t>(id)].used) {
    return -DAVEOS_EINVAL;
  }
  return p->ptimers_[static_cast<size_t>(id)].overrun;
}

KStatus Process::timer_delete(int id) {
  Process* p = current;
  if (p == nullptr || id < 0 ||
      static_cast<size_t>(id) >= p->ptimers_.size() ||
      !p->ptimers_[static_cast<size_t>(id)].used) {
    return kerr(KError::Inval);
  }
  p->ptimers_[static_cast<size_t>(id)] = PosixTimer{};
  if (p->posix_timer_count_ > 0) {
    p->posix_timer_count_--;
  }
  p->sigpending_uncharge();
  arm_reprogram();
  return kok();
}

KStatus Process::timer_settime(int id, int flags, uintptr_t neu_uaddr,
                               uintptr_t old_uaddr) {
  Process* p = current;
  if (p == nullptr || p->state != PROC_LIVE || id < 0 ||
      static_cast<size_t>(id) >= p->ptimers_.size() ||
      !p->ptimers_[static_cast<size_t>(id)].used ||
      (flags & ~kTimerAbstime) != 0) {
    return kerr(KError::Inval);
  }
  PosixTimer* tm = &p->ptimers_[static_cast<size_t>(id)];
  uint64_t now = timer.monotonic_ns();
  if (old_uaddr != 0) {
    DaveItimerspec old{};
    ns_to_timespec(tm->interval_ns, &old.it_interval);
    ns_to_timespec(remaining_ns(tm->next_ns, now), &old.it_value);
    if (!UAccess::copyout(old_uaddr, &old, sizeof(old))) {
      return kerr(KError::Fault);
    }
  }
  if (neu_uaddr == 0) {
    return kok();
  }
  DaveItimerspec neu{};
  if (!UAccess::copyin(&neu, neu_uaddr, sizeof(neu))) {
    return kerr(KError::Fault);
  }
  uint64_t interval = 0;
  uint64_t value = 0;
  if (!sub_to_ns(neu.it_interval.tv_sec, neu.it_interval.tv_nsec, 1000000000,
                 &interval) ||
      !sub_to_ns(neu.it_value.tv_sec, neu.it_value.tv_nsec, 1000000000,
                 &value)) {
    return kerr(KError::Inval);
  }
  tm->interval_ns = interval;
  tm->overrun = 0;
  if (value == 0) {
    tm->next_ns = 0;
  } else if ((flags & kTimerAbstime) != 0) {
    if (tm->clock == DAVEOS_CLOCK_REALTIME) {
      int64_t mono = static_cast<int64_t>(value) - timer.wall_offset_ns();
      tm->next_ns = mono > 0 ? static_cast<uint64_t>(mono) : 0;
    } else {
      tm->next_ns = value;
    }
    if (tm->next_ns != 0 && tm->next_ns <= now) {
      tm->next_ns = now;
    }
  } else {
    tm->next_ns = now + value;
  }
  arm_reprogram();
  return kok();
}

KStatus Process::timer_gettime(int id, uintptr_t cur_uaddr) {
  return timer_settime(id, 0, 0, cur_uaddr);
}

KStatus Process::sigqueue(uint32_t pid, int sig, int32_t value) {
  if (!daveos_sig_valid(sig) || daveos_sig_uncatchable(sig)) {
    return kerr(KError::Inval);
  }
  Process* p = find(pid);
  if (p == nullptr || (p->state != PROC_LIVE && p->state != PROC_STOPPED)) {
    return kerr(KError::NotFound);
  }
  if (!signal_permitted(p)) {
    return kerr(KError::Perm);
  }
  uint64_t handler = p->sig_handler[sig];
  if (handler == DAVEOS_SIG_IGN ||
      (handler == DAVEOS_SIG_DFL && daveos_sig_default_ignore(sig))) {
    return kok();
  }
  if (!p->pend_queued(sig, value)) {
    return kerr(KError::Again);
  }
  if (p == current && scheduler.current != nullptr) {
    return kok();
  }
  for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
    uint64_t bit = daveos_sig_bit(sig);
    /* Skip threads that block |sig|, unless one is parked in sigwait for it. */
    if ((t->sig_mask & bit) != 0 && (t->sigwait_watch & bit) == 0) {
      continue;
    }
    if (t->state == THREAD_SLEEPING || t->state == THREAD_WAITING) {
      scheduler.wake(*t);
      break;
    }
  }
  return kok();
}

namespace {

uint64_t g_soonest = UINT64_MAX;
uint64_t g_now = 0;

uint64_t advance_deadline(uint64_t next, uint64_t interval, uint64_t now) {
  if (interval == 0 || next == 0) {
    return 0;
  }
  if (next > now) {
    return next;
  }
  uint64_t late = now - next;
  if (interval > UINT64_MAX / 2 || late / interval > UINT64_MAX / interval) {
    return 0;
  }
  uint64_t steps = late / interval + 1;
  if (steps != 0 && interval > UINT64_MAX / steps) {
    return 0;
  }
  uint64_t add = steps * interval;
  if (next > UINT64_MAX - add) {
    return 0;
  }
  return next + add;
}

void note_deadline(Process* p) {
  if (p->it_real_next_ns_ != 0 && p->it_real_next_ns_ < g_soonest) {
    g_soonest = p->it_real_next_ns_;
  }
  for (size_t i = 0; i < p->ptimers_.size(); i++) {
    uint64_t ns = p->ptimers_[i].next_ns;
    if (p->ptimers_[i].used && ns != 0 && ns < g_soonest) {
      g_soonest = ns;
    }
  }
}

void wake_for(Process* p, int sig) {
  uint64_t bit = daveos_sig_bit(sig);
  for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
    /* Skip threads that block |sig|, unless one is parked in sigwait for it. */
    if ((t->sig_mask & bit) != 0 && (t->sigwait_watch & bit) == 0) {
      continue;
    }
    if (t == scheduler.current || t->waiting_mutex != nullptr) {
      continue;
    }
    if (t->state == THREAD_SLEEPING || t->state == THREAD_WAITING) {
      scheduler.wake(*t);
      /* Wake every waiter that can take |sig| (sigtimedwait on the note
       * signal plus any unblocked thread). Returning after the first left
       * a blocked note-waiter asleep when another sleeping thread was
       * listed first. */
    }
  }
}

void post_timer_signal(Process* p, int sig, int32_t value, bool queued) {
  if (!daveos_sig_valid(sig)) {
    return;
  }
  uint64_t handler = p->sig_handler[sig];
  if (handler == DAVEOS_SIG_IGN ||
      (handler == DAVEOS_SIG_DFL && daveos_sig_default_ignore(sig))) {
    return;
  }
  if (!queued || !p->pend_queued(sig, value)) {
    p->pend_coalesced(sig);
  }
  wake_for(p, sig);
}

void fire_process(Process* p) {
  if (p->it_real_next_ns_ != 0 && p->it_real_next_ns_ <= g_now) {
    p->it_real_next_ns_ =
        advance_deadline(p->it_real_next_ns_, p->it_real_interval_ns_, g_now);
    post_timer_signal(p, DAVEOS_SIGALRM, 0, false);
  }
  for (size_t i = 0; i < p->ptimers_.size(); i++) {
    Process::PosixTimer* tm = &p->ptimers_[i];
    if (!tm->used || tm->next_ns == 0 || tm->next_ns > g_now) {
      continue;
    }
    uint64_t steps = 1;
    if (tm->interval_ns != 0 && tm->next_ns <= g_now) {
      steps = (g_now - tm->next_ns) / tm->interval_ns + 1;
    }
    tm->next_ns = advance_deadline(tm->next_ns, tm->interval_ns, g_now);
    if (tm->sig != 0) {
      bool const pending =
          (p->sig_pending & daveos_sig_bit(tm->sig)) != 0;
      if (pending) {
        tm->overrun += static_cast<int>(steps);
      } else {
        tm->overrun = steps > 1 ? static_cast<int>(steps - 1) : 0;
      }
      if (tm->overrun > 32767) {
        tm->overrun = 32767;
      }
      post_timer_signal(p, tm->sig, tm->value, true);
    }
  }
}

}  // namespace

uint64_t Process::next_timer_deadline_ns() {
  g_soonest = UINT64_MAX;
  each_live(note_deadline);
  return g_soonest;
}

void Process::service_timers(uint64_t now_mono_ns) {
  g_now = now_mono_ns;
  each_live(fire_process);
}
