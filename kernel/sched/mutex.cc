#include "mutex.h"

#include "irqsave.h"
#include "thread.h"

void Mutex::wait_enqueue(Thread* t) {
  Thread** link = &wait_head_;
  /* Higher priority (lower number) first; equal priority stays FIFO. */
  while (*link != nullptr && (*link)->priority <= t->priority) {
    link = &(*link)->mutex_wait_next;
  }
  t->mutex_wait_next = *link;
  *link = t;
}

Thread* Mutex::wait_dequeue_highest() {
  Thread* t = wait_head_;
  if (t == nullptr) {
    return nullptr;
  }
  wait_head_ = t->mutex_wait_next;
  t->mutex_wait_next = nullptr;
  return t;
}

void Mutex::propagate_pi(Thread* waiter) {
  Thread* owner = owner_;
  while (owner != nullptr) {
    if (waiter->priority >= owner->priority) {
      break;
    }
    scheduler.reprioritize(*owner, waiter->priority);
    Mutex* next = owner->waiting_mutex;
    if (next == nullptr) {
      break;
    }
    owner = next->owner_;
  }
}

bool Mutex::try_lock() {
  IrqSave lock;
  Thread* self = scheduler.current;
  if (self == nullptr || owner_ != nullptr) {
    return false;
  }
  owner_ = self;
  return true;
}

void Mutex::lock() {
  Thread* self = scheduler.current;
  contract_assert(self != nullptr);

  for (;;) {
    /* Keep IRQs masked through thread_block(), same as Scheduler::delay:
     * otherwise a tick can preempt after state=WAITING and corrupt the
     * ready queue / lose the wakeup before the trap frame is saved. */
    IrqSave lock;
    if (owner_ == nullptr) {
      owner_ = self;
      self->waiting_mutex = nullptr;
      return;
    }
    contract_assert(owner_ != self); /* non-recursive */

    wait_enqueue(self);
    self->waiting_mutex = this;
    self->state = THREAD_WAITING;
    propagate_pi(self);
    thread_block();
    /* unlock() transferred ownership before wake. */
    if (owner_ == self) {
      self->waiting_mutex = nullptr;
      return;
    }
  }
}

void Mutex::unlock() {
  Thread* self = scheduler.current;
  contract_assert(self != nullptr);

  Thread* next = nullptr;
  {
    IrqSave lock;
    contract_assert(owner_ == self);

    next = wait_dequeue_highest();
    if (next != nullptr) {
      owner_ = next;
      next->waiting_mutex = nullptr;
      uint8_t eff = next->base_priority;
      for (Thread* w = wait_head_; w != nullptr; w = w->mutex_wait_next) {
        if (w->priority < eff) {
          eff = w->priority;
        }
      }
      next->priority = eff;
    } else {
      owner_ = nullptr;
    }

    scheduler.reprioritize(*self, self->base_priority);
  }

  if (next != nullptr) {
    scheduler.wake(*next);
    /*
     * Only yield when handing off to a waiter (PI fairness). Uncontended
     * unlock must not yield: pipe write sets kick_reader then unlocks before
     * try_complete_reader — a yield here parks the writer while the reader
     * is still THREAD_WAITING and never woken, deadlocking the pipeline.
     *
     * Also skip if self is already WAITING (IoBlock): yielding would save a
     * kernel frame over the user SVC frame and park via yield_switch instead
     * of block_switch, wedging console wake after the next prompt.
     */
    if (self->state == THREAD_RUNNING) {
      thread_yield();
    }
  }
}
