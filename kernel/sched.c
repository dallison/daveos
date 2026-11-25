#include "thread.h"

#include <stdint.h>
#include <string.h>

Thread *sched_current;
volatile uint32_t sched_ticks;

static Thread threads[THREAD_MAX];
static Thread *ready_heads[THREAD_PRIO_MAX];
static Thread *ready_tails[THREAD_PRIO_MAX];
static uint32_t ready_mask;
static Thread *sleep_list;
static Thread idle_thread;
static int sched_started;

void thread_yield(void);
void thread_block(void);
void cpu_disable_irqs(void);
void cpu_enable_irqs(void);
void cpu_wfi(void);

static void ready_add(Thread *t) {
  uint8_t p = t->priority;
  t->ready_next = NULL;
  if (ready_tails[p] != NULL) {
    ready_tails[p]->ready_next = t;
  } else {
    ready_heads[p] = t;
  }
  ready_tails[p] = t;
  ready_mask |= (1u << p);
}

static void ready_remove_head(uint8_t p) {
  Thread *t = ready_heads[p];
  ready_heads[p] = t->ready_next;
  if (ready_heads[p] == NULL) {
    ready_tails[p] = NULL;
    ready_mask &= ~(1u << p);
  }
  t->ready_next = NULL;
}

static int highest_ready_prio(void) {
  for (int p = 0; p < THREAD_PRIO_MAX; p++) {
    if (ready_mask & (1u << p)) {
      return p;
    }
  }
  return -1;
}

static Thread *ready_pop_highest(void) {
  int p = highest_ready_prio();
  if (p < 0) {
    return &idle_thread;
  }
  Thread *t = ready_heads[p];
  ready_remove_head((uint8_t)p);
  return t;
}

/*
 * Pick who should run. A higher-priority (lower number) ready thread always
 * wins. Equal priority keeps the current thread (FIFO, no time slice).
 */
static Thread *choose_next(void) {
  int p = highest_ready_prio();
  if (p < 0) {
    if (sched_current->state == THREAD_RUNNING) {
      return sched_current;
    }
    return &idle_thread;
  }

  Thread *cand = ready_heads[p];
  if (sched_current->state == THREAD_RUNNING &&
      (int)sched_current->priority <= p) {
    return sched_current;
  }
  return cand;
}

static void sleep_add(Thread *t) {
  t->sleep_next = sleep_list;
  sleep_list = t;
}

static void wake_sleepers(void) {
  Thread *prev = NULL;
  Thread *t = sleep_list;
  while (t != NULL) {
    Thread *next = t->sleep_next;
    if (t->state == THREAD_SLEEPING && t->wake_tick <= sched_ticks) {
      if (prev != NULL) {
        prev->sleep_next = next;
      } else {
        sleep_list = next;
      }
      t->sleep_next = NULL;
      t->state = THREAD_READY;
      ready_add(t);
    } else {
      prev = t;
    }
    t = next;
  }
}

static void thread_exit(void) {
  cpu_disable_irqs();
  sched_current->state = THREAD_UNUSED;
  thread_block();
  for (;;) {
  }
}

static TrapFrame *init_frame(void *stack, uint32_t stack_size,
                             thread_entry_t entry, void *arg) {
  uintptr_t top = ((uintptr_t)stack + stack_size) & ~(uintptr_t)0xf;
  TrapFrame *f = (TrapFrame *)(top - TRAP_FRAME_SIZE);
  memset(f, 0, sizeof(*f));
  f->x[0] = (uint64_t)arg;
  f->x[30] = (uint64_t)thread_exit;
  f->elr = (uint64_t)entry;
  f->spsr = 0x5; /* EL1h, IRQs enabled after eret */
  return f;
}

void sched_init(void) {
  memset(threads, 0, sizeof(threads));
  memset(ready_heads, 0, sizeof(ready_heads));
  memset(ready_tails, 0, sizeof(ready_tails));
  ready_mask = 0;
  sleep_list = NULL;
  sched_ticks = 0;
  sched_started = 0;

  memset(&idle_thread, 0, sizeof(idle_thread));
  idle_thread.id = 0xff;
  idle_thread.priority = THREAD_PRIO_IDLE;
  idle_thread.state = THREAD_RUNNING;
  idle_thread.name = "idle";
  sched_current = &idle_thread;
}

int thread_create(const char *name, thread_entry_t entry, void *arg,
                  uint8_t priority, void *stack, uint32_t stack_size) {
  if (priority >= THREAD_PRIO_IDLE || stack_size < THREAD_STACK_MIN ||
      entry == NULL || stack == NULL) {
    return -1;
  }

  Thread *t = NULL;
  for (int i = 0; i < THREAD_MAX; i++) {
    if (threads[i].state == THREAD_UNUSED) {
      t = &threads[i];
      t->id = (uint8_t)i;
      break;
    }
  }
  if (t == NULL) {
    return -1;
  }

  t->name = name != NULL ? name : "?";
  t->priority = priority;
  t->wake_tick = 0;
  t->ready_next = NULL;
  t->sleep_next = NULL;
  t->sp = init_frame(stack, stack_size, entry, arg);
  t->state = THREAD_READY;
  ready_add(t);
  return (int)t->id;
}

void sched_on_tick(void) {
  if (!sched_started) {
    return;
  }
  sched_ticks++;
  wake_sleepers();
}

uint64_t sched_from_irq(uint64_t sp) {
  if (!sched_started) {
    return sp;
  }

  sched_current->sp = (TrapFrame *)sp;

  Thread *next = choose_next();
  if (next == sched_current) {
    return sp;
  }

  if (sched_current->state == THREAD_RUNNING) {
    sched_current->state = THREAD_READY;
    ready_add(sched_current);
  }

  /* next has strictly higher priority, so its ready list is untouched. */
  ready_remove_head(next->priority);
  next->state = THREAD_RUNNING;
  sched_current = next;
  return (uint64_t)sched_current->sp;
}

uint64_t sched_yield_switch(uint64_t sp) {
  sched_current->sp = (TrapFrame *)sp;
  if (sched_current->state == THREAD_RUNNING) {
    sched_current->state = THREAD_READY;
    ready_add(sched_current);
  }
  Thread *next = ready_pop_highest();
  next->state = THREAD_RUNNING;
  sched_current = next;
  return (uint64_t)sched_current->sp;
}

uint64_t sched_block_switch(uint64_t sp) {
  sched_current->sp = (TrapFrame *)sp;
  Thread *next = ready_pop_highest();
  next->state = THREAD_RUNNING;
  sched_current = next;
  return (uint64_t)sched_current->sp;
}

void sched_sleep_current(uint32_t ticks) {
  sched_current->wake_tick = sched_ticks + ticks;
  sched_current->state = THREAD_SLEEPING;
  sleep_add(sched_current);
}

void thread_delay(uint32_t ticks) {
  if (ticks == 0) {
    thread_yield();
    return;
  }

  cpu_disable_irqs();
  sched_sleep_current(ticks);
  thread_block();
}

void sched_start(void) {
  sched_started = 1;
  idle_thread.state = THREAD_RUNNING;
  sched_current = &idle_thread;
  cpu_enable_irqs();

  for (;;) {
    if (ready_mask != 0) {
      thread_yield();
    } else {
      cpu_wfi();
    }
  }
}
