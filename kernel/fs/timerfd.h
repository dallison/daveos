#pragma once

#include "device.h"
#include "kresult.h"
#include "poll_wait.h"

#include <cstdint>
#include <memory>

/* clockid_t values we accept (match libc <time.h>). */
#define DAVEOS_CLOCK_REALTIME 0
#define DAVEOS_CLOCK_MONOTONIC 1

/* timerfd_create flags. */
#define DAVEOS_TFD_NONBLOCK 0x800u
#define DAVEOS_TFD_CLOEXEC 0x80000u

/* timerfd_settime flags. */
#define DAVEOS_TFD_TIMER_ABSTIME 1u

/* Matches Linux itimerspec with fixed-width fields (LP64). */
struct DaveTimespec {
  int64_t tv_sec;
  int64_t tv_nsec;
};

struct DaveItimerspec {
  DaveTimespec it_interval;
  DaveTimespec it_value;
};

struct Thread;
class Process;

/*
 * timerfd with CNTPCT-based nanosecond deadlines. The physical timer is
 * reprogrammed to the earliest armed deadline (see Timer::reprogram).
 */
class TimerFd : public Device {
 public:
  [[nodiscard]] static std::unique_ptr<TimerFd> create(int clockid,
                                                       uint32_t flags);
  ~TimerFd() override;

  /* Called from Timer::handle_irq with current monotonic ns. */
  static void on_time(uint64_t now_mono_ns);

  /* Soonest armed deadline in monotonic ns, or UINT64_MAX if none. */
  [[nodiscard]] static uint64_t next_deadline_ns();

  [[nodiscard]] KStatus settime(int flags, const DaveItimerspec& neu,
                                DaveItimerspec* old_out);
  [[nodiscard]] KStatus gettime(DaveItimerspec* out) const
      pre(out != nullptr);

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] uint16_t poll(uint16_t events) const override;

  void poll_subscribe(PollWaiter* w) override;
  void poll_unsubscribe(PollWaiter* w) override;

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] TimerFd* as_timerfd() override { return this; }

 private:
  TimerFd() = default;

  static bool cancel_reader_io(Thread* t, void* ctx, int64_t* partial_out);
  void arm_locked();
  void disarm_locked();
  void finish_reader(int64_t result);
  void expire_one(uint64_t now_mono_ns);
  void fill_itimerspec(DaveItimerspec* out, uint64_t now_mono_ns) const;
  void wake_pollers_locked();

  uint32_t flags_ = 0;
  int clockid_ = DAVEOS_CLOCK_MONOTONIC;
  uint64_t expirations_ = 0;
  uint64_t interval_ns_ = 0; /* 0 = oneshot */
  uint64_t next_ns_ = 0;     /* monotonic ns; 0 = disarmed */
  bool armed_ = false;
  PollWaitQueue pollers_;

  Thread* reader_wait_ = nullptr;
  Process* reader_proc_ = nullptr;
  uintptr_t reader_buf_ = 0;

  TimerFd* armed_next_ = nullptr;
  static TimerFd* armed_head_;
};
