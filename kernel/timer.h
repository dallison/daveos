#pragma once

#include <stdint.h>

/*
 * Generic timer (CNTP) timekeeping + IRQ.
 *
 * Scheduling still advances on a 100 Hz quantum, but the physical timer
 * may fire earlier for timerfd deadlines (CNTPCT-based, ~ns).
 */
class Timer {
 public:
  void init();
  /* Arm this CPU's CNTP. Does not touch the distributor. */
  void init_cpu();
  void handle_irq();

  /* Recompute CNTP_TVAL from the sooner of next sched tick / timerfd. */
  void reprogram();

  [[nodiscard]] uint64_t freq() const { return freq_; }
  [[nodiscard]] uint64_t count() const;
  [[nodiscard]] uint64_t monotonic_ns() const;
  [[nodiscard]] uint64_t realtime_ns() const;
  /* Convert CNTPCT delta ↔ nanoseconds. */
  [[nodiscard]] uint64_t cnt_to_ns(uint64_t cnt) const;
  [[nodiscard]] uint64_t ns_to_cnt(uint64_t ns) const;

  /* Wall clock offset for realtime (also published to the vDSO vvar). */
  void set_wall_offset_ns(int64_t offset_ns);
  [[nodiscard]] int64_t wall_offset_ns() const { return wall_offset_ns_; }

 private:
  void reprogram_at(uint64_t now_cnt);

  uint64_t freq_ = 0;
  uint64_t sched_period_cnt_ = 0;
  /* realtime_ns = monotonic_ns + wall_offset_ns_ (boot defaults to 0). */
  int64_t wall_offset_ns_ = 0;
};

extern Timer timer;
