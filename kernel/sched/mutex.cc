#include "mutex.h"

#include "irqsave.h"
#include "thread.h"
#include "tombstone.h"
#include "safety.h"

#include <stdio.h>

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
  if (wait_head_ == nullptr) {
    return nullptr;
  }
  Thread** best = &wait_head_;
  for (Thread** link = &wait_head_; *link != nullptr;
       link = &(*link)->mutex_wait_next) {
    if ((*link)->priority < (*best)->priority) {
      best = link;
    }
  }
  Thread* t = *best;
  *best = t->mutex_wait_next;
  t->mutex_wait_next = nullptr;
  return t;
}

uint8_t Mutex::effective_prio_locked(const Thread* t) {
  uint8_t eff = t->base_priority;
  for (Mutex* m = t->owned_mutexes; m != nullptr; m = m->owned_next_) {
    for (Thread* w = m->wait_head_; w != nullptr; w = w->mutex_wait_next) {
      if (w->priority < eff) {
        eff = w->priority;
      }
    }
  }
  return eff;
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

void Mutex::adopt(Thread* t) {
  owned_next_ = t->owned_mutexes;
  t->owned_mutexes = this;
}

void Mutex::drop_owned(Thread* t) {
  Mutex** link = &t->owned_mutexes;
  while (*link != nullptr) {
    if (*link == this) {
      *link = owned_next_;
      owned_next_ = nullptr;
      return;
    }
    link = &(*link)->owned_next_;
  }
}

void Mutex::remove_waiter(Thread* t) {
  Thread** link = &wait_head_;
  while (*link != nullptr) {
    if (*link == t) {
      *link = t->mutex_wait_next;
      t->mutex_wait_next = nullptr;
      if (t->waiting_mutex == this) {
        t->waiting_mutex = nullptr;
      }
      return;
    }
    link = &(*link)->mutex_wait_next;
  }
  if (t->waiting_mutex == this) {
    t->waiting_mutex = nullptr;
  }
}

Thread* Mutex::handoff_locked(Thread* self) {
  drop_owned(self);
  Thread* next = wait_dequeue_highest();
  if (next != nullptr) {
    owner_ = next;
    next->waiting_mutex = nullptr;
    adopt(next);
    next->priority = effective_prio_locked(next);
  } else {
    owner_ = nullptr;
  }
  scheduler.reprioritize(*self, effective_prio_locked(self));
  return next;
}

void Mutex::release_thread(Thread* t) {
  if (t == nullptr) {
    return;
  }
  for (;;) {
    Thread* next = nullptr;
    {
      IrqSave lock;
      if (t->waiting_mutex != nullptr) {
        t->waiting_mutex->remove_waiter(t);
      }
      Mutex* held = t->owned_mutexes;
      if (held == nullptr) {
        return;
      }
      if (held->owner_ == t) {
        next = held->handoff_locked(t);
      } else {
        held->drop_owned(t);
      }
    }
    if (next != nullptr) {
      scheduler.wake(*next);
    }
  }
}

bool Mutex::try_lock() {
  IrqSave lock;
  Thread* self = scheduler.current;
  if (self == nullptr || owner_ != nullptr) {
    return false;
  }
  owner_ = self;
  adopt(self);
  return true;
}

bool Mutex::lock_timeout(uint32_t ticks) {
  Thread* self = scheduler.current;
  if (self == nullptr) {
    return false;
  }
  uint32_t waited = 0;
  for (;;) {
    IrqSave lock;
    if (owner_ == nullptr) {
      owner_ = self;
      adopt(self);
      self->waiting_mutex = nullptr;
      return true;
    }
    if (owner_ == self) {
      return true;
    }
    if (waited >= ticks) {
      return false;
    }
    wait_enqueue(self);
    self->waiting_mutex = this;
    self->state = THREAD_WAITING;
    propagate_pi(self);
    thread_block();
    if (owner_ == self) {
      self->waiting_mutex = nullptr;
      return true;
    }
    waited++;
  }
}

void Mutex::lock() {
  if (kSafetyBuild) {
    /* 30 s at 100 Hz. A wedged holder must not stall a safety thread. */
    if (!lock_timeout(3000)) {
      printf("safety: mutex timeout\n");
      for (;;) {
      }
    }
    return;
  }
  Thread* self = scheduler.current;
  /* Crash dumps cannot sleep. Take the mutex if it is free; otherwise
   * continue without it so the tombstone writer can still reach disk. */
  if (kernel_panicking()) {
    if (self == nullptr || owner_ == self) {
      return;
    }
    (void)try_lock();
    return;
  }
  contract_assert(self != nullptr);

  for (;;) {
    /* Keep IRQs masked through thread_block(), same as Scheduler::delay:
     * otherwise a tick can preempt after state=WAITING and corrupt the
     * ready queue / lose the wakeup before the trap frame is saved. */
    IrqSave lock;
    if (owner_ == nullptr) {
      owner_ = self;
      adopt(self);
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

void Mutex::unlock_if_owned() {
  Thread* self = scheduler.current;
  if (self == nullptr) {
    return;
  }
  Thread* next = nullptr;
  {
    IrqSave lock;
    if (owner_ != self) {
      return;
    }
    next = handoff_locked(self);
  }
  if (next != nullptr) {
    scheduler.wake(*next);
    if (self->state == THREAD_RUNNING) {
      thread_yield();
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
    next = handoff_locked(self);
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
