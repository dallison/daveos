#include "thread.h"

#include "cpu.h"
#include "irqsave.h"
#include "process.h"
#include "timerfd.h"
#include "vmm.h"

#include <map>
#include <stdint.h>
#include <string.h>
#include <utility>

namespace {

/*
 * Global C++ constructors do not run from boot.S, so the sleep queue is
 * heap-allocated in Scheduler::init().
 */
std::multimap<uint32_t, Thread*>* sleep_by_tick;

void thread_exit() {
  IrqSave lock;
  scheduler.current->state = THREAD_UNUSED;
  thread_block();
  for (;;) {
  }
}

}  // namespace

/* Ready/sleep helpers require IRQs masked (IrqSave at public entry points). */

void Scheduler::ready_add(Thread* t) {
  uint8_t p = t->priority;
  t->ready_next = nullptr;
  if (ready_tails_[p] != nullptr) {
    ready_tails_[p]->ready_next = t;
  } else {
    ready_heads_[p] = t;
  }
  ready_tails_[p] = t;
  ready_mask_ |= (1u << p);
}

void Scheduler::ready_remove_head(uint8_t p) {
  Thread* t = ready_heads_[p];
  ready_heads_[p] = t->ready_next;
  if (ready_heads_[p] == nullptr) {
    ready_tails_[p] = nullptr;
    ready_mask_ &= ~(1u << p);
  }
  t->ready_next = nullptr;
}

void Scheduler::ready_remove(Thread* t) {
  if (t == nullptr || t->state != THREAD_READY) {
    return;
  }
  uint8_t p = t->priority;
  Thread** link = &ready_heads_[p];
  while (*link != nullptr) {
    if (*link == t) {
      *link = t->ready_next;
      if (ready_tails_[p] == t) {
        ready_tails_[p] = nullptr;
        for (Thread* x = ready_heads_[p]; x != nullptr; x = x->ready_next) {
          ready_tails_[p] = x;
        }
      }
      if (ready_heads_[p] == nullptr) {
        ready_mask_ &= ~(1u << p);
      }
      t->ready_next = nullptr;
      return;
    }
    link = &(*link)->ready_next;
  }
}

int Scheduler::highest_ready_prio() const {
  if (ready_mask_ == 0) {
    return -1;
  }
  /* Priority 0 is highest and occupies bit 0. */
  return __builtin_ctz(ready_mask_);
}

Thread* Scheduler::ready_pop_highest() {
  int p = highest_ready_prio();
  if (p < 0) {
    return &idle_;
  }
  Thread* t = ready_heads_[p];
  ready_remove_head(static_cast<uint8_t>(p));
  return t;
}

Thread* Scheduler::choose_next() {
  int p = highest_ready_prio();
  if (p < 0) {
    if (current->state == THREAD_RUNNING) {
      return current;
    }
    return &idle_;
  }

  Thread* cand = ready_heads_[p];
  if (current->state == THREAD_RUNNING &&
      static_cast<int>(current->priority) <= p) {
    return current;
  }
  return cand;
}

void Scheduler::sleep_add(Thread* t) {
  sleep_by_tick->insert(std::make_pair(t->wake_tick, t));
}

void Scheduler::wake_sleepers() {
  while (!sleep_by_tick->empty()) {
    auto it = sleep_by_tick->begin();
    if (it->first > ticks) {
      break;
    }
    Thread* t = it->second;
    sleep_by_tick->erase(it);
    if (t->state == THREAD_SLEEPING) {
      t->state = THREAD_READY;
      ready_add(t);
    }
  }
}

void Scheduler::apply_aspace(Thread* t) {
  if (t->proc != nullptr && t->proc->state == PROC_LIVE &&
      t->proc->as.l1 != nullptr) {
    Process::current = t->proc;
    t->proc->as.activate();
    cpu_set_sp_el0(t->user_sp);
  } else {
    Process::current = nullptr;
    AddrSpace::activate_kernel();
  }
}

void Scheduler::switch_to(Thread* prev, Thread* next) {
  if (prev != nullptr && prev->proc != nullptr &&
      prev->proc->state == PROC_LIVE) {
    prev->user_sp = cpu_get_sp_el0();
  }
  next->state = THREAD_RUNNING;
  current = next;
  apply_aspace(next);
  reclaim_unused(prev);
}

void Scheduler::reclaim_unused(Thread* t) {
  if (t == nullptr || t == &idle_ || t->state != THREAD_UNUSED) {
    return;
  }
  free_thread(t);
}

TrapFrame* Scheduler::init_frame(void* stack, uint32_t stack_size,
                                 thread_entry_t entry, void* arg) {
  uintptr_t top =
      (reinterpret_cast<uintptr_t>(stack) + stack_size) & ~(uintptr_t)0xf;
  TrapFrame* f = reinterpret_cast<TrapFrame*>(top - TRAP_FRAME_SIZE);
  memset(f, 0, sizeof(*f));
  f->x[0] = reinterpret_cast<uint64_t>(arg);
  f->x[30] = reinterpret_cast<uint64_t>(&thread_exit);
  f->elr = reinterpret_cast<uint64_t>(entry);
  f->spsr = 0x5; /* EL1h, IRQs enabled after eret */
  return f;
}

void Scheduler::init() {
  memset(threads_, 0, sizeof(threads_));
  memset(ready_heads_, 0, sizeof(ready_heads_));
  memset(ready_tails_, 0, sizeof(ready_tails_));
  ready_mask_ = 0;
  free_list_ = nullptr;
  for (int i = THREAD_MAX - 1; i >= 0; i--) {
    threads_[i].id = static_cast<uint8_t>(i);
    threads_[i].state = THREAD_UNUSED;
    threads_[i].ready_next = free_list_;
    free_list_ = &threads_[i];
  }
  sleep_by_tick = new std::multimap<uint32_t, Thread*>();
  ticks = 0;
  started_ = 0;

  memset(&idle_, 0, sizeof(idle_));
  idle_.id = 0xff;
  idle_.priority = THREAD_PRIO_IDLE;
  idle_.state = THREAD_RUNNING;
  idle_.name = "idle";
  idle_.proc = nullptr;
  current = &idle_;
}

Thread* Scheduler::alloc_thread() {
  IrqSave lock;
  Thread* t = free_list_;
  if (t == nullptr) {
    return nullptr;
  }
  free_list_ = t->ready_next;
  uint8_t id = t->id;
  memset(t, 0, sizeof(*t));
  t->id = id;
  t->state = THREAD_UNUSED;
  return t;
}

void Scheduler::free_thread(Thread* t) {
  IrqSave lock;
  if (t == &idle_) {
    return;
  }
  t->state = THREAD_UNUSED;
  t->proc = nullptr;
  t->sp = nullptr;
  t->ready_next = free_list_;
  free_list_ = t;
}

void Scheduler::make_ready(Thread* t) {
  IrqSave lock;
  t->state = THREAD_READY;
  ready_add(t);
}

void Scheduler::wake(Thread* t) {
  IrqSave lock;
  if (t->state == THREAD_WAITING) {
    t->state = THREAD_READY;
    ready_add(t);
    return;
  }
  /* Early wake for timed poll/select/epoll (thread is on the sleep map). */
  if (t->state == THREAD_SLEEPING && sleep_by_tick != nullptr) {
    for (auto it = sleep_by_tick->begin(); it != sleep_by_tick->end();) {
      if (it->second == t) {
        it = sleep_by_tick->erase(it);
      } else {
        ++it;
      }
    }
    t->state = THREAD_READY;
    ready_add(t);
  }
}

void Scheduler::park(Thread* t) {
  IrqSave lock;
  if (t == &idle_ || t == current) {
    return;
  }
  if (t->state == THREAD_READY) {
    ready_remove(t);
  } else if (t->state == THREAD_SLEEPING && sleep_by_tick != nullptr) {
    for (auto it = sleep_by_tick->begin(); it != sleep_by_tick->end();) {
      if (it->second == t) {
        it = sleep_by_tick->erase(it);
      } else {
        ++it;
      }
    }
  } else if (t->state != THREAD_WAITING) {
    return;
  }
  t->state = THREAD_WAITING;
}

void Scheduler::unsched(Thread* t) {
  IrqSave lock;
  if (t == &idle_ || t == current) {
    return;
  }
  if (t->state == THREAD_READY) {
    ready_remove(t);
  } else if (t->state == THREAD_SLEEPING && sleep_by_tick != nullptr) {
    for (auto it = sleep_by_tick->begin(); it != sleep_by_tick->end();) {
      if (it->second == t) {
        it = sleep_by_tick->erase(it);
      } else {
        ++it;
      }
    }
  }
  t->state = THREAD_DEAD;
}

KResult<int> Scheduler::create(const char* name, thread_entry_t entry, void* arg,
                               uint8_t priority, void* stack,
                               uint32_t stack_size) {
  /* alloc_thread / make_ready each take IrqSave; init_frame is IRQ-safe. */
  Thread* t = alloc_thread();
  if (t == nullptr) {
    return kerr_t<int>(KError::Nomem);
  }

  t->name = name != nullptr ? name : "?";
  t->priority = priority;
  t->base_priority = priority;
  t->wake_tick = 0;
  t->ready_next = nullptr;
  t->proc = nullptr;
  t->user_sp = 0;
  t->kstack = nullptr;
  t->kstack_size = 0;
  t->waiting_mutex = nullptr;
  t->mutex_wait_next = nullptr;
  t->sp = init_frame(stack, stack_size, entry, arg);
  make_ready(t);
  return static_cast<int>(t->id);
}

void Scheduler::reprioritize(Thread* t, uint8_t effective_prio) {
  IrqSave lock;
  if (t->priority == effective_prio) {
    return;
  }
  if (t->state == THREAD_READY) {
    ready_remove(t);
    t->priority = effective_prio;
    ready_add(t);
  } else {
    t->priority = effective_prio;
  }
}

void Scheduler::on_tick() {
  uint32_t now = 0;
  {
    IrqSave lock;
    if (!started_) {
      return;
    }
    ticks++;
    now = ticks;
    wake_sleepers();
  }
  TimerFd::on_tick(now);
}

uint64_t Scheduler::from_irq(uint64_t sp) {
  IrqSave lock;
  if (!started_) {
    return sp;
  }

  current->sp = reinterpret_cast<TrapFrame*>(sp);

  Thread* next = choose_next();
  if (next == current) {
    return sp;
  }

  Thread* prev = current;
  if (prev->state == THREAD_RUNNING) {
    prev->state = THREAD_READY;
    ready_add(prev);
  }

  ready_remove_head(next->priority);
  switch_to(prev, next);
  return reinterpret_cast<uint64_t>(current->sp);
}

uint64_t Scheduler::yield_switch(uint64_t sp) {
  IrqSave lock;
  current->sp = reinterpret_cast<TrapFrame*>(sp);
  Thread* prev = current;
  if (prev->state == THREAD_RUNNING) {
    prev->state = THREAD_READY;
    ready_add(prev);
  }
  Thread* next = ready_pop_highest();
  switch_to(prev, next);
  return reinterpret_cast<uint64_t>(current->sp);
}

uint64_t Scheduler::block_switch(uint64_t sp) {
  IrqSave lock;
  auto* tf = reinterpret_cast<TrapFrame*>(sp);
  current->sp = tf;
  /* Apply IoBlock completion even if a waker hit a stale IRQ frame. */
  if (current->has_block_result) {
    tf->x[0] = static_cast<uint64_t>(current->block_result);
    current->has_block_result = 0;
  }
  /*
   * Woken before park (accept IoBlock completed via connect on another
   * thread). Result is in x[0]; return without switching.
   */
  if (current->state == THREAD_READY || current->state == THREAD_RUNNING) {
    if (current->state == THREAD_READY) {
      ready_remove(current);
      current->state = THREAD_RUNNING;
    }
    return sp;
  }
  Thread* prev = current;
  Thread* next = ready_pop_highest();
  switch_to(prev, next);
  if (current->has_block_result && current->sp != nullptr) {
    current->sp->x[0] = static_cast<uint64_t>(current->block_result);
    current->has_block_result = 0;
  }
  return reinterpret_cast<uint64_t>(current->sp);
}

void Scheduler::sleep_current(uint32_t ticks_count) {
  IrqSave lock;
  current->wake_tick = ticks + ticks_count;
  current->state = THREAD_SLEEPING;
  sleep_add(current);
}

void Scheduler::delay(uint32_t ticks_count) {
  if (ticks_count == 0) {
    thread_yield();
    return;
  }

  /* Mask IRQs until the trap frame is saved inside thread_block. */
  IrqSave lock;
  current->wake_tick = ticks + ticks_count;
  current->state = THREAD_SLEEPING;
  sleep_add(current);
  thread_block();
}

void Scheduler::start() {
  started_ = 1;
  idle_.state = THREAD_RUNNING;
  current = &idle_;
  apply_aspace(&idle_);
  cpu_enable_irqs();

  for (;;) {
    if (ready_mask_ != 0) {
      thread_yield();
    } else {
      cpu_wfi();
    }
  }
}

Scheduler scheduler;

extern "C" uint64_t sched_from_irq(uint64_t sp) {
  return scheduler.from_irq(sp);
}

extern "C" uint64_t sched_yield_switch(uint64_t sp) {
  return scheduler.yield_switch(sp);
}

extern "C" uint64_t sched_block_switch(uint64_t sp) {
  return scheduler.block_switch(sp);
}
