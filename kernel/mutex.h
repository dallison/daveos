#ifndef DAVEOS_MUTEX_H_
#define DAVEOS_MUTEX_H_

#include "kresult.h"

#include <cstdint>

struct Thread;

/*
 * Sleeping mutex with priority inheritance for the fixed-priority scheduler.
 *
 * - Uncontended lock/unlock are IRQ-safe critical sections only (no sleep).
 * - Contended lock sleeps (THREAD_WAITING) and boosts the owner's effective
 *   priority to the waiter's (and follows the waiting_mutex chain).
 * - Wait queue is priority-ordered (highest first); equal prio is FIFO.
 * - Non-recursive: lock by the owner again is a contract violation.
 * - Not IRQ-safe to call lock() from an interrupt handler (may sleep).
 *
 * Keep IrqSave for short non-blocking sections (PMM, ready queues, heap).
 * Use Mutex when the critical section may run long enough to sleep.
 */
class Mutex {
 public:
  Mutex() = default;

  Mutex(const Mutex&) = delete;
  Mutex& operator=(const Mutex&) = delete;

  void lock();
  void unlock();
  [[nodiscard]] bool try_lock();

  [[nodiscard]] Thread* owner() const { return owner_; }

 private:
  void wait_enqueue(Thread* t) pre(t != nullptr);
  [[nodiscard]] Thread* wait_dequeue_highest();
  void propagate_pi(Thread* waiter) pre(waiter != nullptr);

  Thread* owner_ = nullptr;
  Thread* wait_head_ = nullptr; /* priority-sorted intrusive list */
};

/* RAII lock guard. */
class MutexGuard {
 public:
  explicit MutexGuard(Mutex& m) : mutex_(&m) { mutex_->lock(); }
  ~MutexGuard() { mutex_->unlock(); }

  MutexGuard(const MutexGuard&) = delete;
  MutexGuard& operator=(const MutexGuard&) = delete;

 private:
  Mutex* mutex_;
};

static_assert(KernelObject<Mutex>);
static_assert(KernelObject<MutexGuard>);

#endif /* DAVEOS_MUTEX_H_ */
