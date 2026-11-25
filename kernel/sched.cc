#include "thread.h"

#include "process.h"
#include "vmm.h"

#include <stdint.h>
#include <string.h>

Thread* sched_current;
volatile uint32_t sched_ticks;

namespace {

Thread threads[THREAD_MAX];
Thread* ready_heads[THREAD_PRIO_MAX];
Thread* ready_tails[THREAD_PRIO_MAX];
uint32_t ready_mask;
Thread* sleep_list;
Thread idle_thread;
int sched_started;

}  // namespace

extern "C" {
void cpu_disable_irqs(void);
void cpu_enable_irqs(void);
void cpu_wfi(void);
uint64_t cpu_get_sp_el0(void);
void cpu_set_sp_el0(uint64_t sp);
}

namespace {

void ready_add(Thread* t) {
  uint8_t p = t->priority;
  t->ready_next = nullptr;
  if (ready_tails[p] != nullptr) {
    ready_tails[p]->ready_next = t;
  } else {
    ready_heads[p] = t;
  }
  ready_tails[p] = t;
  ready_mask |= (1u << p);
}

void ready_remove_head(uint8_t p) {
  Thread* t = ready_heads[p];
  ready_heads[p] = t->ready_next;
  if (ready_heads[p] == nullptr) {
    ready_tails[p] = nullptr;
    ready_mask &= ~(1u << p);
  }
  t->ready_next = nullptr;
}

int highest_ready_prio() {
  for (int p = 0; p < THREAD_PRIO_MAX; p++) {
    if (ready_mask & (1u << p)) {
      return p;
    }
  }
  return -1;
}

Thread* ready_pop_highest() {
  int p = highest_ready_prio();
  if (p < 0) {
    return &idle_thread;
  }
  Thread* t = ready_heads[p];
  ready_remove_head(static_cast<uint8_t>(p));
  return t;
}

/*
 * Pick who should run. A higher-priority (lower number) ready thread always
 * wins. Equal priority keeps the current thread (FIFO, no time slice).
 */
Thread* choose_next() {
  int p = highest_ready_prio();
  if (p < 0) {
    if (sched_current->state == THREAD_RUNNING) {
      return sched_current;
    }
    return &idle_thread;
  }

  Thread* cand = ready_heads[p];
  if (sched_current->state == THREAD_RUNNING &&
      static_cast<int>(sched_current->priority) <= p) {
    return sched_current;
  }
  return cand;
}

void sleep_add(Thread* t) {
  t->sleep_next = sleep_list;
  sleep_list = t;
}

void wake_sleepers() {
  Thread* prev = nullptr;
  Thread* t = sleep_list;
  while (t != nullptr) {
    Thread* next = t->sleep_next;
    if (t->state == THREAD_SLEEPING && t->wake_tick <= sched_ticks) {
      if (prev != nullptr) {
        prev->sleep_next = next;
      } else {
        sleep_list = next;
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

void apply_aspace(Thread* t) {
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

void switch_to(Thread* prev, Thread* next) {
  if (prev != nullptr && prev->proc != nullptr &&
      prev->proc->state == PROC_LIVE) {
    prev->user_sp = cpu_get_sp_el0();
  }
  next->state = THREAD_RUNNING;
  sched_current = next;
  apply_aspace(next);
}

void thread_exit() {
  cpu_disable_irqs();
  sched_current->state = THREAD_UNUSED;
  thread_block();
  for (;;) {
  }
}

TrapFrame* init_frame(void* stack, uint32_t stack_size, thread_entry_t entry,
                      void* arg) {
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

}  // namespace

void Scheduler::init() {
  memset(threads, 0, sizeof(threads));
  memset(ready_heads, 0, sizeof(ready_heads));
  memset(ready_tails, 0, sizeof(ready_tails));
  ready_mask = 0;
  sleep_list = nullptr;
  sched_ticks = 0;
  sched_started = 0;

  memset(&idle_thread, 0, sizeof(idle_thread));
  idle_thread.id = 0xff;
  idle_thread.priority = THREAD_PRIO_IDLE;
  idle_thread.state = THREAD_RUNNING;
  idle_thread.name = "idle";
  idle_thread.proc = nullptr;
  sched_current = &idle_thread;
}

Thread* Scheduler::alloc_thread() {
  for (int i = 0; i < THREAD_MAX; i++) {
    if (threads[i].state == THREAD_UNUSED) {
      Thread* t = &threads[i];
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
  if (!sched_started) {
    return;
  }
  sched_ticks++;
  wake_sleepers();
}

uint64_t Scheduler::from_irq(uint64_t sp) {
  if (!sched_started) {
    return sp;
  }

  sched_current->sp = reinterpret_cast<TrapFrame*>(sp);

  Thread* next = choose_next();
  if (next == sched_current) {
    return sp;
  }

  Thread* prev = sched_current;
  if (prev->state == THREAD_RUNNING) {
    prev->state = THREAD_READY;
    ready_add(prev);
  }

  ready_remove_head(next->priority);
  switch_to(prev, next);
  return reinterpret_cast<uint64_t>(sched_current->sp);
}

uint64_t Scheduler::yield_switch(uint64_t sp) {
  sched_current->sp = reinterpret_cast<TrapFrame*>(sp);
  Thread* prev = sched_current;
  if (prev->state == THREAD_RUNNING) {
    prev->state = THREAD_READY;
    ready_add(prev);
  }
  Thread* next = ready_pop_highest();
  switch_to(prev, next);
  return reinterpret_cast<uint64_t>(sched_current->sp);
}

uint64_t Scheduler::block_switch(uint64_t sp) {
  sched_current->sp = reinterpret_cast<TrapFrame*>(sp);
  Thread* prev = sched_current;
  Thread* next = ready_pop_highest();
  switch_to(prev, next);
  return reinterpret_cast<uint64_t>(sched_current->sp);
}

void Scheduler::sleep_current(uint32_t ticks) {
  sched_current->wake_tick = sched_ticks + ticks;
  sched_current->state = THREAD_SLEEPING;
  sleep_add(sched_current);
}

void Scheduler::delay(uint32_t ticks) {
  if (ticks == 0) {
    thread_yield();
    return;
  }

  cpu_disable_irqs();
  sleep_current(ticks);
  thread_block();
}

void Scheduler::start() {
  sched_started = 1;
  idle_thread.state = THREAD_RUNNING;
  sched_current = &idle_thread;
  apply_aspace(&idle_thread);
  cpu_enable_irqs();

  for (;;) {
    if (ready_mask != 0) {
      thread_yield();
    } else {
      cpu_wfi();
    }
  }
}

/* extern "C" shims called from context.S. */
extern "C" uint64_t sched_from_irq(uint64_t sp) {
  return Scheduler::from_irq(sp);
}

extern "C" uint64_t sched_yield_switch(uint64_t sp) {
  return Scheduler::yield_switch(sp);
}

extern "C" uint64_t sched_block_switch(uint64_t sp) {
  return Scheduler::block_switch(sp);
}
