#pragma once

#include <atomic>
#include <stdint.h>

/*
 * Fair spinlock. The ticket word is a DaveCC std::atomic (ldaxr/stlxr).
 * IRQs are the caller's problem: SchedLock and the kernel lock mask them
 * when they must not be interrupted while holding the ticket.
 */
class TicketLock {
 public:
  void lock() {
    uint32_t ticket = next_.fetch_add(1, std::memory_order_relaxed);
    while (owner_.load(std::memory_order_acquire) != ticket) {
      __asm__ volatile("yield" : : : "memory");
    }
  }

  void unlock() { owner_.fetch_add(1, std::memory_order_release); }

 private:
  std::atomic<uint32_t> next_{0};
  std::atomic<uint32_t> owner_{0};
};
