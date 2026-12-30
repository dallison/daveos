#include "timer.h"

#include "board.h"
#include "cpu.h"
#include "cyw43455.h"
#include "genet.h"
#include "intc.h"
#include "irqsave.h"
#include "process.h"
#include "pty.h"
#if DAVEOS_CONFIG_SERVICES
#include "dev/service_net.h"
#endif
#include "tcp.h"
#include "thread.h"
#include "timerfd.h"
#include "uart.h"
#include "vdso.h"
#include "safety.h"

#include <stdint.h>


/* Scheduling tick rate (Hz). 100 Hz → 10 ms quantum for delays. */
#define SCHED_HZ 100u

void Timer::init_cpu() {
  if (freq_ == 0) {
    freq_ = timer_get_freq();
    if (freq_ == 0) {
      freq_ = 1;
    }
    sched_period_cnt_ = freq_ / SCHED_HZ;
    if (sched_period_cnt_ == 0) {
      sched_period_cnt_ = 1;
    }
  }
  this_cpu()->next_sched_cnt = timer_get_count() + sched_period_cnt_;
  if (this_cpu()->index == 0) {
    reprogram_at(timer_get_count());
  } else {
    uint64_t now = timer_get_count();
    uint64_t target = this_cpu()->next_sched_cnt;
    uint64_t delta = target > now ? target - now : 1;
    if (delta > 0x7fffffffu) {
      delta = 0x7fffffffu;
    }
    timer_program(delta);
  }
  timer_enable();
}

void Timer::init() {
  Intc::init();
  Intc::enable_irq(BOARD_IRQ_TIMER);
  uart.init_irq();
  init_cpu();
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
  if (this_cpu()->index != 0) {
    /* CNTP is per CPU. Timerfds are serviced on CPU 0. */
    Intc::send_ipi(0, 1);
    return;
  }
  reprogram_at(timer_get_count());
}

void Timer::reprogram_at(uint64_t now_cnt) {
  uint64_t target = this_cpu()->next_sched_cnt;
  uint64_t soon_ns = TimerFd::next_deadline_ns();
  const uint64_t alarm_ns = Process::next_timer_deadline_ns();
  const uint64_t pty_ns = pty_next_deadline_ns();
  const uint64_t con_ns = console_tty_next_deadline_ns();
  if (alarm_ns < soon_ns) {
    soon_ns = alarm_ns;
  }
  if (pty_ns < soon_ns) {
    soon_ns = pty_ns;
  }
  if (con_ns < soon_ns) {
    soon_ns = con_ns;
  }
  if (soon_ns != UINT64_MAX) {
    /* Deadline is absolute monotonic ns → absolute CNTPCT. */
    uint64_t tfd_cnt = ns_to_cnt(soon_ns);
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
  cpu_pmu_sample();
  uint64_t now = timer_get_count();
  bool primary = this_cpu()->index == 0;

  /* Timerfds stay on CPU 0 so the armed list is not walked from two CPUs. */
  if (primary) {
    uint64_t now_ns = cnt_to_ns(now);
    TimerFd::on_time(now_ns);
    Process::service_timers(now_ns);
    pty_service_timeouts(now_ns);
    console_tty_service_timeouts(now_ns);
#ifdef BOARD_GENET_BASE
    Genet::service(now_ns);
#endif
#if DAVEOS_CONFIG_SERVICES
    service_nic_service(now_ns);
#endif
#ifdef DAVEOS_BOARD_RPI4
    Cyw43455::service(now_ns);
#endif
    Tcp::service(now_ns);
  }

  uint64_t next = this_cpu()->next_sched_cnt;
  if (now >= next) {
    unsigned catchup = 0;
    while (now >= next && catchup < SCHED_HZ) {
      next += sched_period_cnt_;
      catchup++;
    }
    this_cpu()->next_sched_cnt = next;
    while (catchup-- > 0) {
      if (primary) {
        scheduler.on_tick();
        safety_watchdog_kick();
        safety_smmu_poll();
      } else {
        scheduler.on_cpu_tick();
      }
    }
  }

  if (primary) {
    reprogram_at(now);
  } else {
    uint64_t delta = 1;
    if (this_cpu()->next_sched_cnt > now) {
      delta = this_cpu()->next_sched_cnt - now;
    }
    if (delta > 0x7fffffffu) {
      delta = 0x7fffffffu;
    }
    timer_program(delta);
  }
}

Timer timer;
