#include "thread.h"

#include "process.h"
#include "vmm.h"

#include <stdint.h>
#include <string.h>

extern "C" {
void cpu_disable_irqs(void);
void cpu_enable_irqs(void);
void cpu_wfi(void);
uint64_t cpu_get_sp_el0(void);
void cpu_set_sp_el0(uint64_t sp);
}

namespace {

void thread_exit() {
  cpu_disable_irqs();
  scheduler.current->state = THREAD_UNUSED;
  thread_block();
  for (;;) {
  }
}

}  // namespace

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

int Scheduler::highest_ready_prio() const {
  for (int p = 0; p < THREAD_PRIO_MAX; p++) {
    if (ready_mask_ & (1u << p)) {
      return p;
    }
  }
  return -1;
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
  t->sleep_next = sleep_list_;
  sleep_list_ = t;
}

void Scheduler::wake_sleepers() {
  Thread* prev = nullptr;
  Thread* t = sleep_list_;
  while (t != nullptr) {
    Thread* next = t->sleep_next;
    if (t->state == THREAD_SLEEPING && t->wake_tick <= ticks) {
      if (prev != nullptr) {
        prev->sleep_next = next;
      } else {
        sleep_list_ = next;
      }
      t->sleep_next = nullptr;
      t->state = THREAD_READY;
      ready_add(t);
    } else {
      prev = t;
    }
    t = next;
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
  sleep_list_ = nullptr;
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
  for (int i = 0; i < THREAD_MAX; i++) {
    if (threads_[i].state == THREAD_UNUSED) {
      Thread* t = &threads_[i];
      memset(t, 0, sizeof(*t));
      t->id = static_cast<uint8_t>(i);
      t->state = THREAD_UNUSED;
      return t;
    }
  }
  return nullptr;
}

void Scheduler::make_ready(Thread* t) {
  if (t == nullptr) {
    return;
  }
  t->state = THREAD_READY;
  ready_add(t);
}

void Scheduler::wake(Thread* t) {
  if (t == nullptr || t->state != THREAD_WAITING) {
    return;
  }
  t->state = THREAD_READY;
  ready_add(t);
}

int Scheduler::create(const char* name, thread_entry_t entry, void* arg,
                      uint8_t priority, void* stack, uint32_t stack_size) {
  if (priority >= THREAD_PRIO_IDLE || stack_size < THREAD_STACK_MIN ||
      entry == nullptr || stack == nullptr) {
    return -1;
  }

  Thread* t = alloc_thread();
  if (t == nullptr) {
    return -1;
  }

  t->name = name != nullptr ? name : "?";
  t->priority = priority;
  t->wake_tick = 0;
  t->ready_next = nullptr;
  t->sleep_next = nullptr;
  t->proc = nullptr;
  t->user_sp = 0;
  t->kstack = nullptr;
  t->kstack_size = 0;
  t->sp = init_frame(stack, stack_size, entry, arg);
  make_ready(t);
  return static_cast<int>(t->id);
}

void Scheduler::on_tick() {
  if (!started_) {
    return;
  }
  ticks++;
  wake_sleepers();
}

uint64_t Scheduler::from_irq(uint64_t sp) {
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
  current->sp = reinterpret_cast<TrapFrame*>(sp);
  Thread* prev = current;
  Thread* next = ready_pop_highest();
  switch_to(prev, next);
  return reinterpret_cast<uint64_t>(current->sp);
}

void Scheduler::sleep_current(uint32_t ticks_count) {
  current->wake_tick = ticks + ticks_count;
  current->state = THREAD_SLEEPING;
  sleep_add(current);
}

void Scheduler::delay(uint32_t ticks_count) {
  if (ticks_count == 0) {
    thread_yield();
    return;
  }

  cpu_disable_irqs();
  sleep_current(ticks_count);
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
