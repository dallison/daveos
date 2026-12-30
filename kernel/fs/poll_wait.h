#pragma once

#include "thread.h"

/*
 * Stack-allocated poll waiter linked into a File object's wait queue.
 * wake_all() sets signaled and wakes the thread (WAITING or SLEEPING)
 * but leaves the waiter linked until unsubscribe/remove.
 */
struct PollWaiter {
  Thread* thread = nullptr;
  PollWaiter* next = nullptr;
  bool signaled = false;
  /* A duplex socket waits on two different pipes at once. */
  PollWaiter* socket_out_next = nullptr;
};

/* Intrusive singly-linked wait queue; caller serializes with object lock. */
class PollWaitQueue {
 public:
  void add(PollWaiter* w) {
    w->signaled = false;
    w->next = head_;
    head_ = w;
  }

  void remove(PollWaiter* w) {
    PollWaiter** link = &head_;
    while (*link != nullptr) {
      if (*link == w) {
        *link = w->next;
        w->next = nullptr;
        return;
      }
      link = &(*link)->next;
    }
  }

  /* Signal every waiter; leave them linked for unsubscribe. */
  void wake_all() {
    for (PollWaiter* w = head_; w != nullptr; w = w->next) {
      w->signaled = true;
      wake(*w);
    }
  }

  /* A subscribed thread can still block on a mutex while it checks its files.
   * Only unlock() may wake it then: the mutex queue does not expect anyone
   * else. |signaled| stops it from parking later. */
  static void wake(PollWaiter& w) {
    if (w.thread != nullptr && w.thread->waiting_mutex == nullptr) {
      scheduler.wake(*w.thread);
    }
  }

  /* Detach the whole list (destructor / teardown). */
  [[nodiscard]] PollWaiter* take_all() {
    PollWaiter* h = head_;
    head_ = nullptr;
    return h;
  }

 private:
  PollWaiter* head_ = nullptr;
};

inline void poll_wake_list(PollWaiter* list) {
  while (list != nullptr) {
    PollWaiter* w = list;
    list = w->next;
    w->next = nullptr;
    w->signaled = true;
    PollWaitQueue::wake(*w);
  }
}

