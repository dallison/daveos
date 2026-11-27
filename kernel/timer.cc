#include "timer.h"

#include "gic.h"
#include "irqsave.h"
#include "thread.h"
#include "timerfd.h"
#include "uart.h"
#include "vdso.h"

#include <stdint.h>

/* Assembly helpers (timer_asm.S). */
extern "C" {
uint64_t timer_get_freq(void);
uint64_t timer_get_count(void);
void timer_program(uint64_t ticks);
void timer_enable(void);
}

/* Scheduling tick rate (Hz). 100 Hz → 10 ms quantum for delays. */
#define SCHED_HZ 100u

void Timer::init() {
  gic.init();
  gic.enable_irq(IRQ_CNTP);
  uart.init_irq();
  freq_ = timer_get_freq();
  if (freq_ == 0) {
    freq_ = 1;
  }
  sched_period_cnt_ = freq_ / SCHED_HZ;
  if (sched_period_cnt_ == 0) {
    sched_period_cnt_ = 1;
  }
  next_sched_cnt_ = timer_get_count() + sched_period_cnt_;
  reprogram_at(timer_get_count());
  timer_enable();
  vdso_update(freq_, wall_offset_ns_);
  /* IRQs stay masked until scheduler.start / explicit enable. */
}

void Timer::set_wall_offset_ns(int64_t offset_ns) {
  wall_offset_ns_ = offset_ns;
  vdso_update(freq_, wall_offset_ns_);
}

uint64_t Timer::count() const { return timer_get_count(); }

uint64_t Timer::cnt_to_ns(uint64_t cnt) const {
  /* ns = cnt * 1e9 / freq, avoid overflow via 128-bit-ish split. */
  uint64_t sec = cnt / freq_;
  uint64_t rem = cnt % freq_;
  return sec * 1000000000ull + (rem * 1000000000ull) / freq_;
}

uint64_t Timer::ns_to_cnt(uint64_t ns) const {
  uint64_t sec = ns / 1000000000ull;
  uint64_t rem = ns % 1000000000ull;
  return sec * freq_ + (rem * freq_) / 1000000000ull;
}

uint64_t Timer::monotonic_ns() const { return cnt_to_ns(timer_get_count()); }

uint64_t Timer::realtime_ns() const {
  int64_t mono = static_cast<int64_t>(monotonic_ns());
  int64_t wall = mono + wall_offset_ns_;
  if (wall < 0) {
    wall = 0;
  }
  return static_cast<uint64_t>(wall);
}

void Timer::reprogram() {
  IrqSave lock;
  reprogram_at(timer_get_count());
}

void Timer::reprogram_at(uint64_t now_cnt) {
  uint64_t target = next_sched_cnt_;
  uint64_t tfd_ns = TimerFd::next_deadline_ns();
  if (tfd_ns != UINT64_MAX) {
    /* Deadline is absolute monotonic ns → absolute CNTPCT. */
    uint64_t tfd_cnt = ns_to_cnt(tfd_ns);
    if (tfd_cnt < target) {
      target = tfd_cnt;
    }
  }
  uint64_t delta = 1;
  if (target > now_cnt) {
    delta = target - now_cnt;
  }
  /* Hardware TVAL is 32-bit signed on some implementations; clamp. */
  if (delta > 0x7fffffffu) {
    delta = 0x7fffffffu;
  }
  timer_program(delta);
}

void Timer::handle_irq() {
  uint64_t now = timer_get_count();

  /* Always evaluate timerfds against CNTPCT (ns deadlines). */
  TimerFd::on_time(cnt_to_ns(now));

  if (now >= next_sched_cnt_) {
    unsigned catchup = 0;
    while (now >= next_sched_cnt_ && catchup < SCHED_HZ) {
      next_sched_cnt_ += sched_period_cnt_;
      catchup++;
    }
    while (catchup-- > 0) {
      scheduler.on_tick();
    }
  }

  reprogram_at(now);
}

Timer timer;
