#pragma once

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
  /* Wait up to |ticks| scheduler ticks. False on timeout. */
  [[nodiscard]] bool lock_timeout(uint32_t ticks);
  void unlock();
  /* unlock() when this thread still owns the mutex. A no-op if teardown
   * already handed the lock off, so a skipped destructor is safe. */
  void unlock_if_owned();
  [[nodiscard]] bool try_lock();

  [[nodiscard]] Thread* owner() const { return owner_; }

  /* A killed thread does not run MutexGuard destructors. Drop every mutex
   * it owns, dequeue it if it is waiting, and hand each lock to the next
   * waiter so a freed TCB cannot keep the filesystem locked. */
  static void release_thread(Thread* t);

 private:
  void wait_enqueue(Thread* t) pre(t != nullptr);
  [[nodiscard]] Thread* wait_dequeue_highest();
  void propagate_pi(Thread* waiter) pre(waiter != nullptr);
  void adopt(Thread* t) pre(t != nullptr);
  void drop_owned(Thread* t) pre(t != nullptr);
  void remove_waiter(Thread* t) pre(t != nullptr);
  [[nodiscard]] static uint8_t effective_prio_locked(const Thread* t)
      pre(t != nullptr);
  [[nodiscard]] Thread* handoff_locked(Thread* self) pre(self != nullptr);

  Thread* owner_ = nullptr;
  Thread* wait_head_ = nullptr; /* priority-sorted intrusive list */
  Mutex* owned_next_ = nullptr; /* next mutex owned by owner_ */
};

/* RAII lock guard. */
class MutexGuard {
 public:
  explicit MutexGuard(Mutex& m) : mutex_(&m) { mutex_->lock(); }
  ~MutexGuard() { mutex_->unlock_if_owned(); }

  MutexGuard(const MutexGuard&) = delete;
  MutexGuard& operator=(const MutexGuard&) = delete;

 private:
  Mutex* mutex_;
};

static_assert(KernelObject<Mutex>);
static_assert(KernelObject<MutexGuard>);

