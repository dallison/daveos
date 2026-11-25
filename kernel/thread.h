#ifndef DAVEOS_THREAD_H_
#define DAVEOS_THREAD_H_

#include <stdint.h>

/*
 * Fixed-priority preemptive real-time scheduler.
 *
 * Priority 0 is highest, 31 is lowest (idle). Within a priority, threads
 * run FIFO until they block, delay, or yield — no time-slicing, so a
 * runnable higher-priority thread always preempts a lower one on the
 * next scheduling point (timer wake or voluntary switch).
 */

#define THREAD_PRIO_MAX 32
#define THREAD_PRIO_IDLE (THREAD_PRIO_MAX - 1)
#define THREAD_MAX 8
#define THREAD_STACK_MIN 4096

#define TRAP_FRAME_SIZE 0x320

typedef void (*thread_entry_t)(void *arg);

typedef struct TrapFrame {
  uint64_t x[31];
  uint64_t elr;
  uint64_t spsr;
  uint64_t pad;
  uint8_t q[32][16];
  uint64_t fpsr;
  uint64_t fpcr;
} TrapFrame;

typedef enum ThreadState {
  THREAD_UNUSED = 0,
  THREAD_READY,
  THREAD_RUNNING,
  THREAD_SLEEPING
} ThreadState;

typedef struct Thread {
  TrapFrame *sp;
  uint8_t priority;
  uint8_t state;
  uint8_t id;
  uint32_t wake_tick;
  struct Thread *ready_next;
  struct Thread *sleep_next;
  const char *name;
} Thread;

extern volatile uint32_t sched_ticks;
extern Thread *sched_current;

void sched_init(void);
int thread_create(const char *name, thread_entry_t entry, void *arg,
                  uint8_t priority, void *stack, uint32_t stack_size);
void sched_start(void); /* becomes idle; does not return */

void thread_yield(void);
void thread_delay(uint32_t ticks); /* sleep for at least `ticks` sched ticks */
void thread_block(void);           /* internal: switch away without requeue */

/* Called from the IRQ path with a full trap frame already on the stack. */
uint64_t sched_from_irq(uint64_t sp);
uint64_t sched_yield_switch(uint64_t sp);
uint64_t sched_block_switch(uint64_t sp);
void sched_on_tick(void);

/* Mark current thread sleeping for `ticks` (caller then block-switches). */
void sched_sleep_current(uint32_t ticks);

#endif /* DAVEOS_THREAD_H_ */
