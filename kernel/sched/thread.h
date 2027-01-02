#pragma once

#include "cpu.h"
#include "cpu_state.h"
#include "daveos_syscalls.h"
#include "kresult.h"
#include "ns.h"
#include "signal.h"
#include "trapframe.h"

#include <stddef.h>
#include <stdint.h>
#include <cstddef>

/*
 * Fixed-priority preemptive scheduler.
 *
 * Priority 0 is highest, idle is last. A runnable higher-priority thread
 * preempts a lower one at the next tick or voluntary switch. SCHED_FIFO
 * and kernel threads stay at the head of their priority until they block.
 * SCHED_OTHER and SCHED_RR share a priority: an EL0 tick spends their
 * slice, then the next thread at that priority runs. Nice changes the
 * SCHED_OTHER slice length, not the queue priority.
 *
 * User processes attach a Thread with proc != nullptr; context switches
 * also swap the user address space, user SP, TLS, and Process::current.
 */

class Process;
class Mutex;

/*
 * 0 is highest. Kernel threads sit at 1..20. User SCHED_FIFO/RR use 21..31
 * (Linux sched_priority 99..1). SCHED_OTHER is PROC_USER_PRIO. Idle is last.
 */
#ifndef SCHED_OTHER
inline constexpr unsigned SCHED_OTHER = 0u;
inline constexpr unsigned SCHED_FIFO = 1u;
inline constexpr unsigned SCHED_RR = 2u;
inline constexpr unsigned SCHED_RESET_ON_FORK = 0x40000000u;
#endif

/* 100 Hz ticks of CPU for a SCHED_OTHER thread. nice -20 -> 20, 0 -> 10, 19 -> 1. */
inline constexpr uint8_t sched_other_slice(int nice) {
  int slice = 10 - nice / 2;
  if (slice < 1) {
    slice = 1;
  }
  if (slice > 20) {
    slice = 20;
  }
  return static_cast<uint8_t>(slice);
}
inline constexpr unsigned THREAD_PRIO_MAX = 64;
inline constexpr unsigned THREAD_PRIO_IDLE = THREAD_PRIO_MAX - 1;
/* Absolute TCB pool size; runtime ceiling is Scheduler::threads_max(). */
inline constexpr size_t THREAD_CAP = DAVEOS_THREADS_CAP;
inline constexpr size_t THREAD_MAX_DEFAULT = DAVEOS_THREADS_MAX_DEFAULT;
inline constexpr uint32_t THREAD_ID_IDLE = 0xffffffffu;
inline constexpr uint32_t THREAD_STACK_MIN = 4096;
/* Usable kernel stack. A page immediately below it is unmapped, so a store
 * off the end faults instead of landing in the heap. A single allocation
 * larger than the guard can jump over that page; the exception vectors
 * switch to a panic stack when SP itself is outside [kstack, kstack+size). */
inline constexpr uint32_t THREAD_KSTACK_SIZE = 65536;
inline constexpr uint32_t THREAD_KSTACK_GUARD = 4096;
/* Per-CPU overflow stack used when a kernel exception arrives with SP
 * outside the published kstack. Crash dumps and the tombstone writer run
 * here, so this is larger than a minimal panic frame. */
inline constexpr uint32_t THREAD_PANIC_STACK_SIZE = 32768;

/* Contiguous frames: guard page, then THREAD_KSTACK_SIZE usable bytes.
 * The pointer returned is the usable base. */
void* thread_alloc_kstack();
void thread_free_kstack(void* kstack);
/* Unmap the boot-stack guard and publish CPU 0's stack range. After
 * directmap.init. Idle stacks for other CPUs are armed as they start. */
void kstack_init();
void kstack_arm_idle(uint32_t cpu);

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
 * Thread control block. Its address stays stable across slot table resizes.
 *
 * priority is the effective priority used by the ready queues (0 = highest).
 * base_priority is the thread's configured priority; Mutex PI may temporarily
 * raise effective priority (lower the numeric value) while a lock is held.
 */
/* User-thread flags (Process-owned EL0 threads). */
inline constexpr uint8_t THREAD_UF_MAIN = 0x01u;
inline constexpr uint8_t THREAD_UF_JOINABLE = 0x02u;
inline constexpr uint8_t THREAD_UF_DETACHED = 0x04u;
inline constexpr uint8_t THREAD_UF_EXITED = 0x08u;
/* clone(CLONE_THREAD) thread: exit ends only this thread (Linux exit). */
inline constexpr uint8_t THREAD_UF_CLONE = 0x10u;
/* Process exit/exec asked this thread to die; it finishes on its own CPU. */
inline constexpr uint8_t THREAD_UF_EXIT_REQ = 0x20u;
/* Resume poll/select/epoll to release subscriptions before thread teardown. */
inline constexpr uint8_t THREAD_UF_POLL_WAIT = 0x40u;

struct Thread;
struct PtraceLink;
namespace Landlock { struct Domain; }
namespace Seccomp { struct Chain; }

/* Free |t|'s kernel stack, or defer the free while a CPU is still on it. */
void thread_release_kstack(Thread* t);
/* Free deferred kernel stacks this CPU is no longer running on. */
extern "C" void sched_drain_deferred_kstacks();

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
  /*
   * CPU index + 1 while a CPU runs this thread or is still on its stack
   * after switching away; 0 once context.S has left it. Fixed offset
   * (THREAD_ON_CPU in context.S).
   */
  uint8_t on_cpu;
  uint32_t id;
  uint32_t wake_tick;
  Thread* ready_next;
  const char* name;
  Process* proc;
  uint64_t user_sp;
  void* kstack;
  uint32_t kstack_size;
  Mutex* waiting_mutex; /* mutex this thread is blocked on, if any */
  Mutex* owned_mutexes = nullptr; /* mutexes this thread currently owns */
  Thread* mutex_wait_next; /* intrusive wait-queue link */
  /*
   * IoBlock completion value. Wakers may race with IRQ frames or EL1
   * thread_block() frames overwriting sp; syscall return / EL0 switch copies
   * this into the real SVC trap frame's x0.
   */
  int64_t block_result;
  uint8_t has_block_result;
  /* A blocked AF_UNIX read can be completed by the writing thread.
   * Keep its sender with the completion, not on the shared socket. */
  using SocketSender = SocketCredentials;
  SocketSender io_sender{};
  /* Set while a read/write/send/recv/accept runs on an O_NONBLOCK fd. */
  uint8_t io_nonblock = 0;
  /* SO_RCVTIMEO / SO_SNDTIMEO for the current socket I/O syscall; 0 = none. */
  int64_t sock_timeout_us = 0;
  /* IoBlock cancellation hook for signal / stop / exit teardown. */
  uint8_t io_cancel_on_stop = 0;
  uint8_t io_cancelled = 0;
  uint8_t io_timed = 0;
  /* THREAD_KICK landed with no cancellable I/O armed; the next nanosleep
   * returns EINTR instead of sleeping. */
  uint8_t kicked = 0;
  /* The current syscall's EINTR came from THREAD_KICK; it must reach user
   * space instead of being restarted. Cleared at syscall exit. */
  uint8_t kick_eintr = 0;
  ThreadIoCancelFn io_cancel = nullptr;
  void* io_cancel_ctx = nullptr;
  uintptr_t io_cancel_tag = 0;
  int64_t io_timeout_result = 0;
  int64_t io_cancel_partial = -1;
  /* Timeout and teardown cancel a held socket RPC; a signal does not. */
  uint8_t io_cancel_force = 0;
  /* Signal arrived while a held RPC is in flight; wait for its reply. */
  uint8_t io_reply_wait = 0;

  /* In-process user threads (proc != nullptr). */
  /* gettid: namespace PID for the leader, system-wide ID for a worker. */
  uint32_t tid = 0;
  uint8_t uflags = 0;
  int exit_code = 0;
  /* Host PID of the child this thread is waiting for in vfork. */
  uint32_t vfork_child = 0;
  Thread* proc_next = nullptr; /* intrusive list on Process::threads */
  Thread* joiner = nullptr;    /* peer blocked in THREAD_JOIN */
  uintptr_t join_result_uaddr = 0; /* user int* for joiner copyout */
  uintptr_t ustack_base = 0;   /* kernel-owned worker stack; 0 = main or caller-owned */
  size_t ustack_size = 0;
  /* Usable bounds are independent of mapping ownership. Adjacent mappings
   * (including TLS) may be indistinguishable in /proc/self/maps. */
  uintptr_t stack_low = 0;
  size_t stack_bytes = 0;
  size_t stack_guard = 0;
  uintptr_t tls_base = 0;
  size_t tls_size = 0;
  uint64_t user_tls = 0; /* cpu_get/set_user_tls */
  /* Alternate signal stack (sigaltstack); SS_DISABLE => inactive. */
  uintptr_t sig_ss_sp = 0;
  size_t sig_ss_size = 0;
  uint32_t sig_ss_flags = DAVEOS_SS_DISABLE;
  /* Last synchronous fault, copied into SA_SIGINFO siginfo. */
  uintptr_t sig_fault_addr = 0;
  int32_t sig_fault_code = 0;
#if DAVEOS_CONFIG_BPF
  /* Only the trapping thread can consume this, on this SVC's EL0 return.
   * It must not coalesce with kill(SIGSYS), or be taken by a signal waiter. */
  struct SeccompTrap {
    uint64_t call_addr;
    int32_t syscall;
    uint16_t data;
    bool pending;
  } sigsys{};
#endif
  /* Blocked set for this thread (sigprocmask / pthread_sigmask). */
  uint64_t sig_mask = 0;
  /* Signals queued at this tid (tgkill / pthread_kill), not process-wide. */
  uint64_t sig_pending = 0;
  /* sigsuspend replaced the mask; the frame restores this one. */
  bool sigsuspend_active = false;
  uint64_t sigsuspend_old = 0;
  /* Non-zero while parked in rt_sigtimedwait: the set it waits for. Signal
   * delivery wakes such a thread even though the set is blocked. */
  uint64_t sigwait_watch = 0;
  /* ELR of an undefined-instruction fault already retried after an icache
   * sync. A second fault at the same PC is a real SIGILL. */
  uint64_t undef_retry_elr = ~uint64_t{0};
  uintptr_t addr_wait_addr = 0; /* non-zero while in ADDR_WAIT */
  uint32_t addr_wait_mask = ~uint32_t{0}; /* FUTEX_WAIT_BITSET selection */
  Thread* addr_wait_next = nullptr;
  /* CLONE_CHILD_CLEARTID: zeroed and futex-woken on exit; 0 = none. */
  uintptr_t clear_tid_uaddr = 0;
  /* PTRACE_SINGLESTEP: arm single-step on return to EL0. */
  uint8_t singlestep_ = 0;
  /* Set while this thread is parked for a ptrace stop. Resume wakes only
   * these threads, so a sibling blocked in read stays blocked. */
  uint8_t ptrace_hold_ = 0;
  /* An independent PTRACE_ATTACH stop overlays the normal sleep/I/O state. */
  bool ptrace_frozen = false;
  PtraceLink* attachment = nullptr;
  /* Scheduler ticks (100 Hz) charged while this thread was current. */
  uint64_t uticks = 0; /* interrupted EL0 */
  uint64_t sticks = 0; /* interrupted EL1, or a kernel thread */
  /* 1: the thread wants to run, but its cgroup is frozen or out of CPU quota. */
  uint8_t cg_hold = 0;
  /* Bit i set: this thread may run on CPU i. ~0 until alloc fills it. */
  uint64_t affinity = 0;
  /* Run queue holding this thread while READY, and the CPU it last ran on. */
  uint8_t rq_cpu = 0;
  uint8_t last_cpu = 0;
  /*
   * Big-kernel-lock depth to restore when this thread resumes in the kernel.
   * Zero while it runs at EL0. Kernel threads are created with depth 1.
   */
  uint32_t bkl_depth = 0;
  /* Linux policy, plus SCHED_RESET_ON_FORK. 0 is SCHED_OTHER. */
  uint32_t sched_policy = 0;
  bool no_new_privs = false;
  Landlock::Domain* landlock = nullptr;
#if DAVEOS_CONFIG_BPF
  Seccomp::Chain* seccomp = nullptr;
#endif
  uint8_t rt_prio = 0;    /* SCHED_FIFO/RR sched_priority, 1..99 */
  int8_t sched_nice = 0;  /* SCHED_OTHER slice weight, -20..19 */
  uint8_t slice_left = 0; /* EL0 ticks left before a same-priority share */
  /* On-CPU syscall profiling. Paused across context switches so blocked
   * time (tty read, nanosleep, ...) is not charged to syscall_ns. */
  uint8_t sys_prof_active = 0;
  uint64_t sys_prof_nr = 0;
  uint64_t sys_prof_run_t0 = 0;
  uint64_t sys_prof_cpu_ticks = 0;
  /* Scoped to a delegated block transfer; zero charges the current process. */
  uint64_t io_cgroup_token = 0;
  /* Out-of-memory state; see mm/oom.h. */
  uint8_t mem_reserve = 0;  /* >0: allocations may use half the PMM reserve */
  uint8_t mem_short = 0;    /* an allocation failed or used the reserve */
  uint8_t mem_no_retry = 0; /* this syscall has had an effect; don't rerun it */
  uint8_t mem_retried = 0;  /* this syscall is already the rerun */
  uint16_t mem_faults = 0;  /* out-of-memory faults since one was handled */
};

inline uint8_t sched_slice(const Thread* t) {
  switch (t->sched_policy & ~SCHED_RESET_ON_FORK) {
    case SCHED_FIFO: return 0;
    case SCHED_RR: return 10;
    default: return sched_other_slice(t->sched_nice);
  }
}

inline bool thread_is_idle(const Thread* t) {
  return t != nullptr && t->id == THREAD_ID_IDLE;
}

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

/* At most this many CPUs. Affinity fits in Thread::affinity. */
inline constexpr uint32_t kMaxCpus = 32;

/*
 * Per-CPU kernel state, pointed at by the arch per-CPU register
 * (cpu_percpu_base). BSS-zeroed; boot.S points the boot CPU at g_cpus[0]
 * before C runs. Idle stacks live here so a secondary can run without the
 * heap.
 */
struct CpuLocal {
  uint32_t index = 0;
  uint32_t online = 0;
  uint32_t bkl_depth = 0;
  uint32_t bkl_handed = 0;
  uint32_t sched_depth = 0;
  uint32_t idle_flag = 0;
  uint32_t irq_from_el0 = 0;
  uint64_t sched_irq_flags = 0;
  Thread* current = nullptr;
  Process* process = nullptr;
  /* Outgoing thread whose on_cpu context.S clears after leaving its stack.
   * Fixed offset (CPU_SWITCH_PREV in context.S). */
  Thread* switch_prev = nullptr;
  /* Usable kernel stack of the thread SP should be in, published from
   * restore_and_eret. Fixed offsets (CPU_KSTACK_LO / CPU_KSTACK_HI).
   * hi == 0 means "not published"; the vector does not treat that as
   * overflow. panic_sp is the top of this CPU's overflow stack. */
  uint64_t kstack_lo = 0;
  uint64_t kstack_hi = 0;
  uint64_t panic_sp = 0;
  uint64_t overflow_sp = 0;
  /* Vector scratch for x1. AFSR1_EL1 does not read back under HVF. */
  uint64_t vector_x1 = 0;
  /* This CPU's ready queue, one FIFO per priority. Scheduler lock. */
  Thread* ready_heads[THREAD_PRIO_MAX]{};
  Thread* ready_tails[THREAD_PRIO_MAX]{};
  uint64_t ready_mask = 0;
  uint32_t nr_ready = 0;
  Thread idle;
  uint64_t user_ticks = 0;
  uint64_t system_ticks = 0;
  uint64_t idle_ticks = 0;
  /* Single-step armed on this CPU (ptrace); see cpu_single_step_arm. */
  uint32_t mdscr_ss = 0;
  /* Pending preemption check for next EL0 exit (set on EL1 IRQ/tick/wakeup). */
  uint32_t need_resched = 0;
  uint64_t ctxt = 0;
  uint64_t irqs = 0;
  /* EL0 switches where a higher-priority thread took the CPU from a
   * running lower-priority one. Same-priority slice rotation is excluded. */
  uint64_t preempt = 0;
  uint64_t next_sched_cnt = 0;
  /* Arch-private state (interrupt controller redistributor, ...). */
  CpuArchState arch;
};

extern "C" {
extern CpuLocal g_cpus[kMaxCpus];
extern uint32_t g_cpu_count;
/* Usable base of each secondary's idle stack. CPU 0 idles on the boot stack.
 * Filled by kstack_init. */
extern uint8_t* g_idle_stacks[kMaxCpus];
}

inline CpuLocal* this_cpu() {
  return reinterpret_cast<CpuLocal*>(cpu_percpu_base());
}

[[nodiscard]] uint64_t cpu_online_mask();

/* scheduler.current is this CPU's thread, not a single global. */
class CurrentThread {
 public:
  [[nodiscard]] Thread* get() const { return this_cpu()->current; }
  operator Thread*() const { return get(); }
  Thread* operator->() const { return get(); }
  Thread* operator=(Thread* t) const {
    this_cpu()->current = t;
    return t;
  }
};

class Scheduler {
 public:
  CurrentThread current{};
  volatile uint32_t ticks = 0;

  void init();
  [[nodiscard]] KResult<int> create(const char* name, thread_entry_t entry,
                                    void* arg, uint8_t priority, void* stack,
                                    uint32_t stack_size)
      pre(entry != nullptr)
      pre(stack != nullptr)
      pre(priority < THREAD_PRIO_IDLE)
      pre(stack_size >= THREAD_STACK_MIN);
  void start(); /* brings up secondaries, then becomes idle; does not return */
  void enter_idle(); /* per-CPU idle loop; does not return */
  [[nodiscard]] uint32_t started_flag() const { return started_; }
  void init_idle_cpu(CpuLocal* cpu);
  void mark_unused_current();

  [[nodiscard]] Thread* alloc_thread();
  /* Return a non-running TCB to the free list (O(1)). */
  void free_thread(Thread& t);
  void make_ready(Thread& t);
  void delay(uint32_t ticks_count);

  [[nodiscard]] size_t threads_max() const { return threads_max_; }
  [[nodiscard]] size_t threads_cap() const { return THREAD_CAP; }
  [[nodiscard]] KStatus set_threads_max(size_t n);

  /* Only the first slot_count() entries have ever needed a TCB. */
  [[nodiscard]] size_t slot_count() const { return slot_count_; }
  [[nodiscard]] Thread* thread_slot(size_t idx) const;
  /*
   * True for a live scheduler-created kernel thread (no Process). Idle is
   * excluded — it is not in the TCB pool.
   */
  [[nodiscard]] bool is_kernel_thread(const Thread* t) const;

  uint64_t from_irq(uint64_t sp);
  uint64_t preempt_el0_exit(uint64_t sp);
  uint64_t yield_switch(uint64_t sp);
  uint64_t block_switch(uint64_t sp);
  void on_tick();      /* CPU 0: global ticks, wakeups, load, account */
  void on_cpu_tick();  /* other CPUs: account this CPU and charge cgroup */
  /* Apply any due 5-second load samples and copy the summed CPU counters. */
  void read_cpu(CpuTimes* out);
  /* One CPU's tick counters (no load average). */
  void read_cpu_n(uint32_t index, CpuTimes* out);
  /* 100 Hz scheduler accounting, independent of elapsed wall time. */
  static constexpr uint64_t kCpuTickNs = 10000000;
  [[nodiscard]] uint64_t current_cpu_time_ns(bool whole_process);
  /* True when 12 samples of one runnable task land near 0.63 / 0.18 / 0.06. */
  [[nodiscard]] bool load_decay_sane() const;
  void sleep_current(uint32_t ticks_count) pre(ticks_count > 0);
  /* Wake WAITING, or early-wake SLEEPING (poll/select/epoll timeout). */
  void wake(Thread& t);
  /*
   * Ready a thread blocked on device I/O, from SLEEPING or WAITING. Unlike
   * wake(), it ignores job-control stop and cgroup holds: the I/O is already
   * complete, and those apply at the next return to EL0.
   */
  void wake_io(Thread& t);
  [[nodiscard]] bool freeze_attached(Thread& t);
  void resume_attached(Thread& t, bool parked);
  /* Drop a non-current thread from ready/sleep and mark it WAITING (stop). */
  void park(Thread& t);
  /* Ensure current is RUNNING and detached from ready/sleep queues. */
  void unpark_current();
  /* Drop a non-current thread from ready/sleep and mark it DEAD. */
  void unsched(Thread& t);

  /*
   * Change effective priority. If READY, moves between ready queues.
   * Used by Mutex priority inheritance; 0 is highest.
   */
  void reprioritize(Thread& t, uint8_t effective_prio);
  /* Store |mask| and move |t| to a CPU it may run on. */
  void set_affinity(Thread& t, uint64_t mask);

 private:
  uint64_t reschedule_el0(uint64_t sp, bool from_irq);
  void sched_lock_acquire();
  void sched_lock_release();
  void sched_lock_release_keep_irqs_off();
  [[nodiscard]] bool eligible(const Thread* t, uint32_t cpu) const;
  [[nodiscard]] bool runnable_on(const Thread* t, uint32_t cpu) const;
  [[nodiscard]] Thread* peek_local(uint32_t cpu) const;
  [[nodiscard]] Thread* peek_steal(uint32_t cpu) const;
  [[nodiscard]] bool has_work(uint32_t cpu) const;
  [[nodiscard]] Thread* pop_next(uint32_t cpu);
  [[nodiscard]] uint32_t pick_runqueue(const Thread* t) const;
  void poke_cpu(uint32_t cpu, const Thread* t);
  void idle_loop();
  void rq_insert(uint32_t cpu, Thread* t);
  void ready_add(Thread* t);
  void ready_remove(Thread* t);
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

  /* Recycle allocated TCBs via ready_next. Unused indices above the
   * high-water mark are an implicit free range, with no TCB allocation. */
  Thread** slots_ = nullptr;
  size_t slot_count_ = 0;
  size_t threads_max_ = THREAD_MAX_DEFAULT;
  Thread* free_list_ = nullptr; /* UNUSED TCBs linked via ready_next */
  volatile uint32_t started_ = 0;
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

/* Convert a microsecond socket timeout into scheduler ticks (10 ms). */
inline uint32_t sock_timeout_ticks(int64_t timeout_us) {
  if (timeout_us <= 0) {
    return 1;
  }
  uint64_t ticks = (static_cast<uint64_t>(timeout_us) + 9999ull) / 10000ull;
  if (ticks == 0) {
    ticks = 1;
  }
  if (ticks > 0xffffffffull) {
    ticks = 0xffffffffull;
  }
  return static_cast<uint32_t>(ticks);
}

/* If the current socket syscall has SO_RCVTIMEO/SO_SNDTIMEO, park with that
 * deadline. Call after thread_arm_io_cancel, which clears io_timed. */
void thread_apply_sock_timeout();

void thread_arm_io_cancel(Thread& t, ThreadIoCancelFn fn, void* ctx,
                         uintptr_t tag = 0, bool cancel_on_stop = false);
void thread_complete_io(Thread& t, int64_t result);
bool thread_cancel_io(Thread& t, int64_t* partial_out = nullptr);
[[nodiscard]] int64_t thread_wait_io();

/* Marks a syscall that must unwind if the thread is torn down while blocked,
 * because its stack holds poll waiters or references. Nests. */
class PollWaitScope {
 public:
  PollWaitScope() : thread_(scheduler.current) {
    if (thread_ != nullptr && (thread_->uflags & THREAD_UF_POLL_WAIT) == 0) {
      thread_->uflags |= THREAD_UF_POLL_WAIT;
    } else {
      thread_ = nullptr;
    }
  }
  ~PollWaitScope() {
    if (thread_ != nullptr) {
      thread_->uflags &= static_cast<uint8_t>(~THREAD_UF_POLL_WAIT);
    }
  }
  PollWaitScope(const PollWaitScope&) = delete;
  PollWaitScope& operator=(const PollWaitScope&) = delete;

 private:
  Thread* thread_;
};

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

