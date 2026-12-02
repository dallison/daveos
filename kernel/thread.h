#pragma once

#include "daveos_syscalls.h"
#include "kresult.h"
#include "signal.h"
#include "trapframe.h"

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
 * also swap the user address space, user SP, TLS, and Process::current.
 */

class Process;
class Mutex;

/*
 * 0 is highest. Kernel threads sit at 1..20; user processes sit in a band
 * around PROC_USER_PRIO (nice -20..19 maps to 12..51); idle is last.
 */
#define THREAD_PRIO_MAX 64
#define THREAD_PRIO_IDLE (THREAD_PRIO_MAX - 1)
/* Absolute TCB pool size; runtime ceiling is Scheduler::threads_max(). */
#define THREAD_CAP DAVEOS_THREADS_CAP
#define THREAD_MAX_DEFAULT DAVEOS_THREADS_MAX_DEFAULT
#define THREAD_ID_IDLE 0xffffu
#define THREAD_STACK_MIN 4096
/* Syscall paths (Subspace, growable FdTable, etc.) need headroom; the
 * malloc block header sits immediately below the usable stack, so overflow
 * there corrupts heap metadata. Usable size plus a redzone below. */
#define THREAD_KSTACK_SIZE 65536
#define THREAD_KSTACK_REDZONE 4096

/* Heap kstacks: redzone below usable SP range so overflow misses malloc hdr. */
void* thread_alloc_kstack();
void thread_free_kstack(void* kstack);

typedef void (*thread_entry_t)(void* arg);

enum ThreadState {
  THREAD_UNUSED = 0,
  THREAD_READY,
  THREAD_RUNNING,
  THREAD_SLEEPING,
  THREAD_WAITING,
  /* Exited user thread; TCB stays off the freelist until Process reap. */
  THREAD_DEAD
};

/*
 * Thread control block. Public data members (POD-style) so the scheduler's
 * thread table can live in BSS with no dynamic construction.
 *
 * priority is the effective priority used by the ready queues (0 = highest).
 * base_priority is the thread's configured priority; Mutex PI may temporarily
 * raise effective priority (lower the numeric value) while a lock is held.
 */
/* User-thread flags (Process-owned EL0 threads). */
#define THREAD_UF_MAIN 0x01u
#define THREAD_UF_JOINABLE 0x02u
#define THREAD_UF_DETACHED 0x04u
#define THREAD_UF_EXITED 0x08u
/* clone(CLONE_THREAD) thread: exit ends only this thread (Linux exit). */
#define THREAD_UF_CLONE 0x10u

struct Thread;

/*
 * Detach |t| from a subsystem wait slot when an IoBlock is aborted by a
 * signal, job-control stop, or process/thread teardown. Returns true if |t|
 * was still queued and removed; returns false if normal completion already
 * consumed the wait slot. If partial progress was already made (e.g. a
 * partially drained pty write), sets *partial_out >= 0.
 */
using ThreadIoCancelFn = bool (*)(Thread* t, void* ctx, int64_t* partial_out);

struct Thread {
  TrapFrame* sp;
  /* Live EL0 SVC trap frame while parked in EL1 thread_block() for IoBlock. */
  TrapFrame* user_tf = nullptr;
  uint8_t priority;      /* effective — ready-queue key */
  uint8_t base_priority; /* configured; restored when PI boosts drop */
  uint8_t state;
  uint16_t id;
  uint32_t wake_tick;
  Thread* ready_next;
  const char* name;
  Process* proc;
  uint64_t user_sp;
  void* kstack;
  uint32_t kstack_size;
  Mutex* waiting_mutex;    /* mutex this thread is blocked on, if any */
  Thread* mutex_wait_next; /* intrusive wait-queue link */
  /*
   * IoBlock completion value. Wakers may race with IRQ frames or EL1
   * thread_block() frames overwriting sp; syscall return / EL0 switch copies
   * this into the real SVC trap frame's x0.
   */
  int64_t block_result;
  uint8_t has_block_result;
  /* Set while a read/write/send/recv/accept runs on an O_NONBLOCK fd. */
  uint8_t io_nonblock = 0;
  /* IoBlock cancellation hook for signal / stop / exit teardown. */
  uint8_t io_cancel_on_stop = 0;
  uint8_t io_cancelled = 0;
  uint8_t io_timed = 0;
  ThreadIoCancelFn io_cancel = nullptr;
  void* io_cancel_ctx = nullptr;
  uintptr_t io_cancel_tag = 0;
  int64_t io_timeout_result = 0;
  int64_t io_cancel_partial = -1;

  /* In-process user threads (proc != nullptr). */
  /* THREAD_SELF / gettid: main thread uses Process::id; others are local. */
  uint32_t tid = 0;
  uint8_t uflags = 0;
  int exit_code = 0;
  Thread* proc_next = nullptr; /* intrusive list on Process::threads */
  Thread* joiner = nullptr;    /* peer blocked in THREAD_JOIN */
  uintptr_t join_result_uaddr = 0; /* user int* for joiner copyout */
  uintptr_t ustack_base = 0;   /* anon mmap for worker stacks; 0 = main */
  size_t ustack_size = 0;
  uintptr_t tls_base = 0;
  size_t tls_size = 0;
  uint64_t user_tls = 0; /* cpu_get/set_user_tls */
  /* Alternate signal stack (sigaltstack); SS_DISABLE => inactive. */
  uintptr_t sig_ss_sp = 0;
  size_t sig_ss_size = 0;
  uint32_t sig_ss_flags = DAVEOS_SS_DISABLE;
  uintptr_t addr_wait_addr = 0; /* non-zero while in ADDR_WAIT */
  Thread* addr_wait_next = nullptr;
  /* CLONE_CHILD_CLEARTID: zeroed and futex-woken on exit; 0 = none. */
  uintptr_t clear_tid_uaddr = 0;
  /* PTRACE_SINGLESTEP: arm MDSCR/SPSR.SS on return to EL0. */
  uint8_t singlestep_ = 0;
  /* Scheduler ticks (100 Hz) charged while this thread was current. */
  uint64_t uticks = 0; /* interrupted EL0 */
  uint64_t sticks = 0; /* interrupted EL1, or a kernel thread */
  /* 1: the thread wants to run, but its cgroup is frozen or out of CPU quota. */
  uint8_t cg_hold = 0;
};

/* Snapshot of /proc/stat and /proc/loadavg counters. load_* is 11-bit fixed. */
struct CpuTimes {
  uint64_t user = 0;
  uint64_t nice = 0;
  uint64_t system = 0;
  uint64_t idle = 0;
  uint64_t iowait = 0;
  uint64_t irq = 0;
  uint64_t softirq = 0;
  uint64_t steal = 0;
  uint64_t guest = 0;
  uint64_t guest_nice = 0;
  uint64_t ctxt = 0;
  uint64_t load_1 = 0;
  uint64_t load_5 = 0;
  uint64_t load_15 = 0;
};

class Scheduler {
 public:
  Thread* current = nullptr;
  volatile uint32_t ticks = 0;

  void init();
  [[nodiscard]] KResult<int> create(const char* name, thread_entry_t entry,
                                    void* arg, uint8_t priority, void* stack,
                                    uint32_t stack_size)
      pre(entry != nullptr)
      pre(stack != nullptr)
      pre(priority < THREAD_PRIO_IDLE)
      pre(stack_size >= THREAD_STACK_MIN);
  void start(); /* becomes idle; does not return */

  [[nodiscard]] Thread* alloc_thread();
  /* Return a non-running TCB to the free list (O(1)). */
  void free_thread(Thread* t) pre(t != nullptr);
  void make_ready(Thread* t) pre(t != nullptr);
  void delay(uint32_t ticks_count);

  [[nodiscard]] size_t threads_max() const { return threads_max_; }
  [[nodiscard]] size_t threads_cap() const { return THREAD_CAP; }
  [[nodiscard]] KStatus set_threads_max(size_t n);

  /* TCB at |idx| in the pool (may be UNUSED); nullptr if out of range. */
  [[nodiscard]] Thread* thread_slot(size_t idx) const;
  /*
   * True for a live scheduler-created kernel thread (no Process). Idle is
   * excluded — it is not in the TCB pool.
   */
  [[nodiscard]] bool is_kernel_thread(const Thread* t) const;

  uint64_t from_irq(uint64_t sp);
  uint64_t yield_switch(uint64_t sp);
  uint64_t block_switch(uint64_t sp);
  void on_tick();
  /* Apply any due 5-second load samples and copy the CPU counters. */
  void read_cpu(CpuTimes* out);
  /* True when 12 samples of one runnable task land near 0.63 / 0.18 / 0.06. */
  [[nodiscard]] bool load_decay_sane() const;
  void sleep_current(uint32_t ticks_count) pre(ticks_count > 0);
  /* Wake WAITING, or early-wake SLEEPING (poll/select/epoll timeout). */
  void wake(Thread* t) pre(t != nullptr);
  /* Drop a non-current thread from ready/sleep and mark it WAITING (stop). */
  void park(Thread* t) pre(t != nullptr);
  /* Ensure current is RUNNING and detached from ready/sleep queues. */
  void unpark_current();
  /* Drop a non-current thread from ready/sleep and mark it DEAD. */
  void unsched(Thread* t) pre(t != nullptr);

  /*
   * Change effective priority. If READY, moves between ready queues.
   * Used by Mutex priority inheritance; 0 is highest.
   */
  void reprioritize(Thread* t, uint8_t effective_prio) pre(t != nullptr);

 private:
  void ready_add(Thread* t);
  void ready_remove_head(uint8_t p);
  void ready_remove(Thread* t);
  int highest_ready_prio() const;
  Thread* ready_pop_highest();
  Thread* choose_next();
  void sleep_add(Thread* t);
  void wake_sleepers();
  void apply_aspace(Thread* t);
  void switch_to(Thread* prev, Thread* next);
  void reclaim_unused(Thread* t);
  void account_tick(bool from_el0);
  void catchup_load();
  [[nodiscard]] uint32_t runnable_count() const;
  TrapFrame* init_frame(void* stack, uint32_t stack_size, thread_entry_t entry,
                        void* arg);

  Thread* threads_ = nullptr; /* heap array of THREAD_CAP TCBs */
  size_t threads_max_ = THREAD_MAX_DEFAULT;
  size_t threads_live_ = 0; /* non-UNUSED, non-idle */
  Thread* ready_heads_[THREAD_PRIO_MAX]{};
  Thread* ready_tails_[THREAD_PRIO_MAX]{};
  Thread* free_list_ = nullptr; /* UNUSED TCBs linked via ready_next */
  /* One bit per priority level; THREAD_PRIO_MAX may exceed 32. */
  uint64_t ready_mask_ = 0;
  Thread idle_{};
  int started_ = 0;
  uint64_t cpu_user_ = 0;
  uint64_t cpu_system_ = 0;
  uint64_t cpu_idle_ = 0;
  uint64_t ctxt_ = 0;
  uint64_t avenrun_[3]{};
  uint32_t load_stamp_ = 0;
  bool load_inited_ = false;
};

extern Scheduler scheduler;

/*
 * True while the current syscall is a non-blocking I/O call. Wait sites must
 * return Again before registering a waiter; an IoBlock that the syscall turns
 * into EAGAIN would leave the thread parked on a wait queue.
 */
inline bool io_nonblock_now() {
  return scheduler.current != nullptr && scheduler.current->io_nonblock != 0;
}

void thread_arm_io_cancel(Thread* t, ThreadIoCancelFn fn, void* ctx,
                          uintptr_t tag = 0, bool cancel_on_stop = false)
    pre(t != nullptr);
void thread_complete_io(Thread* t, int64_t result) pre(t != nullptr);
bool thread_cancel_io(Thread* t, int64_t* partial_out = nullptr)
    pre(t != nullptr);
[[nodiscard]] int64_t thread_wait_io();

/*
 * Context-switch trampolines in context.S. They save a trap frame then call
 * the extern "C" shims below, which forward to scheduler.
 */
extern "C" {
void thread_yield(void);
void thread_block(void);
uint64_t sched_from_irq(uint64_t sp);
uint64_t sched_yield_switch(uint64_t sp);
uint64_t sched_block_switch(uint64_t sp);
}

