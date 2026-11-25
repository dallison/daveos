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
 *
 * User processes attach a Thread with proc != nullptr; context switches
 * also swap TTBR0 / SP_EL0 / Process::current.
 */

class Process;

#define THREAD_PRIO_MAX 32
#define THREAD_PRIO_IDLE (THREAD_PRIO_MAX - 1)
#define THREAD_MAX 16
#define THREAD_STACK_MIN 4096
#define THREAD_KSTACK_SIZE 8192

#define TRAP_FRAME_SIZE 0x320

typedef void (*thread_entry_t)(void* arg);

struct TrapFrame {
  uint64_t x[31];
  uint64_t elr;
  uint64_t spsr;
  uint64_t pad;
  uint8_t q[32][16];
  uint64_t fpsr;
  uint64_t fpcr;
};

enum ThreadState {
  THREAD_UNUSED = 0,
  THREAD_READY,
  THREAD_RUNNING,
  THREAD_SLEEPING,
  THREAD_WAITING
};

/*
 * Thread control block. Public data members (POD-style) so the static
 * thread table lives in BSS with no dynamic construction.
 */
struct Thread {
  TrapFrame* sp;
  uint8_t priority;
  uint8_t state;
  uint8_t id;
  uint32_t wake_tick;
  Thread* ready_next;
  Thread* sleep_next;
  const char* name;
  Process* proc;
  uint64_t user_sp;
  void* kstack;
  uint32_t kstack_size;
};

/*
 * Scheduler state. Exposed as globals so the asm trampolines in context.S
 * (and syscall.cc) can reference sched_current / sched_ticks directly.
 */
extern Thread* sched_current;
extern volatile uint32_t sched_ticks;

class Scheduler {
 public:
  static void init();
  static int create(const char* name, thread_entry_t entry, void* arg,
                    uint8_t priority, void* stack, uint32_t stack_size);
  static void start(); /* becomes idle; does not return */

  /* Allocate a free thread slot (state UNUSED, claimed by caller). */
  static Thread* alloc_thread();

  /* Place a prepared thread on the ready queue. */
  static void make_ready(Thread* t);

  static void delay(uint32_t ticks); /* sleep for at least `ticks` sched ticks */

  /* Called from the IRQ path with a full trap frame already on the stack. */
  static uint64_t from_irq(uint64_t sp);
  static uint64_t yield_switch(uint64_t sp);
  static uint64_t block_switch(uint64_t sp);
  static void on_tick();

  /* Mark current thread sleeping for `ticks` (caller then block-switches). */
  static void sleep_current(uint32_t ticks);

  /* Wake a THREAD_WAITING thread onto the ready queue. */
  static void wake(Thread* t);

  static Thread* current() { return sched_current; }
  static uint32_t ticks() { return sched_ticks; }
};

/*
 * Context-switch trampolines implemented in context.S. They save a trap
 * frame then call the Scheduler::*switch helpers via the extern "C" shims.
 */
extern "C" {
void thread_yield(void);
void thread_block(void);
uint64_t sched_from_irq(uint64_t sp);
uint64_t sched_yield_switch(uint64_t sp);
uint64_t sched_block_switch(uint64_t sp);
}

#endif /* DAVEOS_THREAD_H_ */
