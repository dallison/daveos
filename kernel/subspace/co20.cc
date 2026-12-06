#include "subspace/co20.h"

#include "thread.h"

#include <stdio.h>

namespace subspace::co20 {

void Event::Awaiter::await_suspend(std::coroutine_handle<> h) noexcept {
  event->waiter_ = h;
}

void Event::signal() {
  signaled_ = true;
  if (waiter_) {
    std::coroutine_handle<> h = waiter_;
    waiter_ = {};
    if (sched_ != nullptr) {
      sched_->make_ready(h);
    } else {
      h.resume();
    }
  }
}

Scheduler::Scheduler() : wake_event_(this) {}

Scheduler::~Scheduler() {
  for (size_t i = 0; i < task_count_; i++) {
    if (tasks_[i]) {
      tasks_[i].destroy();
      tasks_[i] = {};
    }
  }
  task_count_ = 0;
}

void Scheduler::spawn(Task task) {
  if (!task.handle_) {
    return;
  }
  if (task_count_ >= kMaxTasks) {
    printf("subspace co20: task table full\n");
    task.handle_.destroy();
    return;
  }
  task.handle_.promise().sched_ = this;
  tasks_[task_count_++] = task.handle_;
  task.handle_ = {};
  make_ready(tasks_[task_count_ - 1]);
}

void Scheduler::make_ready(std::coroutine_handle<> h) {
  if (!h || h.done()) {
    return;
  }
  Thread* to_wake = nullptr;
  {
    MutexGuard g(lock_);
    if (ready_count_ >= kMaxReady) {
      printf("subspace co20: ready queue full\n");
      return;
    }
    ready_[ready_tail_] = h;
    ready_tail_ = (ready_tail_ + 1) % kMaxReady;
    ready_count_++;
    if (host_waiting_ && host_thread_ != nullptr) {
      to_wake = host_thread_;
      host_waiting_ = false;
      host_thread_ = nullptr;
    }
  }
  if (to_wake != nullptr) {
    scheduler.wake(*to_wake);
  }
}

void Scheduler::wake_host() {
  Thread* to_wake = nullptr;
  {
    MutexGuard g(lock_);
    if (host_waiting_ && host_thread_ != nullptr) {
      to_wake = host_thread_;
      host_waiting_ = false;
      host_thread_ = nullptr;
    }
  }
  if (to_wake != nullptr) {
    scheduler.wake(*to_wake);
  }
}

void Scheduler::stop() {
  stop_ = true;
  wake_host();
}

void Scheduler::drain_ready() {
  for (;;) {
    std::coroutine_handle<> h{};
    {
      MutexGuard g(lock_);
      if (ready_count_ == 0) {
        return;
      }
      h = ready_[ready_head_];
      ready_[ready_head_] = {};
      ready_head_ = (ready_head_ + 1) % kMaxReady;
      ready_count_--;
    }
    if (h && !h.done()) {
      h.resume();
    }
  }
}

void Scheduler::reap_done() {
  size_t dst = 0;
  for (size_t i = 0; i < task_count_; i++) {
    auto h = tasks_[i];
    if (!h) {
      continue;
    }
    if (h.done()) {
      h.destroy();
      continue;
    }
    tasks_[dst++] = h;
  }
  task_count_ = dst;
}

void Scheduler::run() {
  stop_ = false;
  while (!stop_) {
    drain_ready();
    reap_done();
    if (stop_) {
      break;
    }
    if (task_count_ == 0) {
      break;
    }

    {
      MutexGuard g(lock_);
      if (ready_count_ > 0) {
        continue;
      }
      if (scheduler.current == nullptr) {
        break;
      }
      /*
       * Arm host_waiting_ before parking. Re-check ready_count_: make_ready
       * may have enqueued between the empty check and arming; without this,
       * the host sleeps forever with work on the queue (Server::call used to
       * paper over that with a yield spin).
       */
      host_thread_ = scheduler.current;
      host_waiting_ = true;
      scheduler.current->state = THREAD_WAITING;
      if (ready_count_ > 0) {
        host_waiting_ = false;
        host_thread_ = nullptr;
        scheduler.current->state = THREAD_RUNNING;
        continue;
      }
    }
    thread_block();
  }
  drain_ready();
  reap_done();
}

}  // namespace subspace::co20
