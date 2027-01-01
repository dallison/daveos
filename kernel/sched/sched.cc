#include "thread.h"

#include "board.h"
#include "daveos_syscalls.h"
#include "cgroup.h"
#include "cpu.h"
#include "directmap.h"
#include "pmm.h"
#include "intc.h"
#include "irq.h"
#include "irqsave.h"
#include "klock.h"
#include "kprof.h"
#include "mutex.h"
#include "physmem.h"
#include "process.h"
#include "ptrace.h"
#include "uthread.h"
#include "smp.h"
#include "spinlock.h"
#include "timer.h"
#include "trapframe.h"
#include "vmm.h"
#include "safety.h"

#include <cstdio>
#include <map>
#include <stdio.h>
#include <new>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <utility>

extern "C" char stack_guard[];
extern "C" char stack_base[];
extern "C" char stack_top[];
extern "C" uint8_t g_panic_stacks[kMaxCpus][THREAD_PANIC_STACK_SIZE];

namespace {

constexpr size_t kStackPages = 1 + THREAD_KSTACK_SIZE / PAGE_SIZE;

void free_run(void* first, size_t pages) {
  auto* base = static_cast<uint8_t*>(first);
  for (size_t i = 0; i < pages; i++) {
    pmm.free(base + i * PAGE_SIZE);
  }
}

}  // namespace

void* thread_alloc_kstack() {
  static_assert(PAGE_SIZE == THREAD_KSTACK_GUARD);
  static_assert(THREAD_KSTACK_SIZE % PAGE_SIZE == 0);
  auto run = pmm.alloc_contiguous(kStackPages, PageUse::Kernel, true);
  if (!run) {
    return nullptr;
  }
  void* guard = *run;
  if (!directmap.hide(guard)) {
    free_run(guard, kStackPages);
    return nullptr;
  }
  void* usable = static_cast<uint8_t*>(guard) + PAGE_SIZE;
  safety_paint_stack(usable, THREAD_KSTACK_SIZE);
  return usable;
}

void thread_free_kstack(void* kstack) {
  if (kstack == nullptr) {
    return;
  }
  void* guard = static_cast<uint8_t*>(kstack) - PAGE_SIZE;
  directmap.reveal(guard);
  free_run(guard, kStackPages);
}

extern "C" void sched_drain_deferred_kstacks();

namespace {

constexpr uint32_t kDeferredKstackCap = 64;
void* g_deferred_kstacks[kMaxCpus][kDeferredKstackCap];
uint32_t g_deferred_kstack_n[kMaxCpus];
void* g_deferred_kstack_overflow[kDeferredKstackCap];
uint32_t g_deferred_kstack_overflow_n;
TicketLock g_deferred_kstack_lock;

bool kstack_contains(void* kstack, uintptr_t addr) {
  const uintptr_t lo = reinterpret_cast<uintptr_t>(kstack);
  return kstack != nullptr && addr >= lo && addr < lo + THREAD_KSTACK_SIZE;
}

bool kstack_still_referenced(void* kstack) {
  if (kstack == nullptr) {
    return false;
  }
  const uint32_t n = g_cpu_count == 0 ? 1u : g_cpu_count;
  for (uint32_t i = 0; i < n && i < kMaxCpus; i++) {
    CpuLocal* cpu = &g_cpus[i];
    if (cpu->kstack_hi != 0 &&
        cpu->kstack_lo == reinterpret_cast<uint64_t>(kstack)) {
      return true;
    }
    if (cpu->current != nullptr && cpu->current->kstack == kstack) {
      return true;
    }
    if (cpu->switch_prev != nullptr && cpu->switch_prev->kstack == kstack) {
      return true;
    }
    if (cpu->current != nullptr && cpu->current->sp != nullptr &&
        kstack_contains(kstack, reinterpret_cast<uintptr_t>(cpu->current->sp))) {
      return true;
    }
  }
  if (kstack_contains(kstack, cpu_get_sp())) {
    return true;
  }
  const size_t slots = scheduler.slot_count();
  for (size_t i = 0; i < slots; i++) {
    Thread* t = scheduler.thread_slot(i);
    if (t != nullptr && t->kstack == kstack) {
      return true;
    }
  }
  return false;
}

/* A CPU still executing on |kstack|, or that has not yet published leaving it. */
CpuLocal* cpu_holding_kstack(void* kstack) {
  const uint32_t n = g_cpu_count == 0 ? 1u : g_cpu_count;
  for (uint32_t i = 0; i < n && i < kMaxCpus; i++) {
    CpuLocal* cpu = &g_cpus[i];
    if (cpu->kstack_hi != 0 &&
        cpu->kstack_lo == reinterpret_cast<uint64_t>(kstack)) {
      return cpu;
    }
    if (cpu->current != nullptr && cpu->current->kstack == kstack) {
      return cpu;
    }
    if (cpu->switch_prev != nullptr && cpu->switch_prev->kstack == kstack) {
      return cpu;
    }
    if (cpu->current != nullptr && cpu->current->sp != nullptr &&
        kstack_contains(kstack, reinterpret_cast<uintptr_t>(cpu->current->sp))) {
      return cpu;
    }
  }
  if (kstack_contains(kstack, cpu_get_sp())) {
    return this_cpu();
  }
  return nullptr;
}

bool defer_kstack_slot(CpuLocal* cpu, void* kstack) {
  if (cpu != nullptr && cpu->index < kMaxCpus &&
      g_deferred_kstack_n[cpu->index] < kDeferredKstackCap) {
    g_deferred_kstacks[cpu->index][g_deferred_kstack_n[cpu->index]++] = kstack;
    return true;
  }
  if (g_deferred_kstack_overflow_n < kDeferredKstackCap) {
    g_deferred_kstack_overflow[g_deferred_kstack_overflow_n++] = kstack;
    return true;
  }
  return false;
}

void defer_kstack(CpuLocal* cpu, void* kstack) {
  /* Drain runs from IRQ entry. The ticket must not stay held across an IRQ
   * on this CPU, or that IRQ spins forever on the same lock. */
  IrqSave irq;
  g_deferred_kstack_lock.lock();
  if (!defer_kstack_slot(cpu, kstack)) {
    /* Queues are full. Keep the stack if a CPU is still on it; otherwise
     * the caller already left it and it can be freed after this returns. */
    g_deferred_kstack_lock.unlock();
    if (!kstack_still_referenced(kstack) &&
        !kstack_contains(kstack, cpu_get_sp())) {
      thread_free_kstack(kstack);
    }
    return;
  }
  g_deferred_kstack_lock.unlock();
}

}  // namespace

void thread_release_kstack(Thread* t) {
  if (t == nullptr || t->kstack == nullptr) {
    return;
  }
  void* kstack = t->kstack;
  CpuLocal* holder = cpu_holding_kstack(kstack);
  t->kstack = nullptr;
  t->kstack_size = 0;
  if (holder != nullptr) {
    defer_kstack(holder, kstack);
    return;
  }
  thread_free_kstack(kstack);
}

extern "C" void sched_drain_deferred_kstacks() {
  CpuLocal* cpu = this_cpu();
  if (cpu == nullptr || cpu->index >= kMaxCpus) {
    return;
  }
  if (g_deferred_kstack_n[cpu->index] == 0 &&
      g_deferred_kstack_overflow_n == 0) {
    return;
  }
  const uintptr_t sp = cpu_get_sp();
  void* ready[kDeferredKstackCap * 2];
  uint32_t nready = 0;
  IrqSave irq;
  g_deferred_kstack_lock.lock();
  uint32_t keep = 0;
  const uint32_t n = g_deferred_kstack_n[cpu->index];
  for (uint32_t i = 0; i < n; i++) {
    void* kstack = g_deferred_kstacks[cpu->index][i];
    if (kstack_contains(kstack, sp) || kstack_still_referenced(kstack)) {
      g_deferred_kstacks[cpu->index][keep++] = kstack;
    } else {
      ready[nready++] = kstack;
    }
  }
  g_deferred_kstack_n[cpu->index] = keep;
  keep = 0;
  const uint32_t nover = g_deferred_kstack_overflow_n;
  for (uint32_t i = 0; i < nover; i++) {
    void* kstack = g_deferred_kstack_overflow[i];
    if (kstack_contains(kstack, sp) || kstack_still_referenced(kstack)) {
      g_deferred_kstack_overflow[keep++] = kstack;
    } else {
      ready[nready++] = kstack;
    }
  }
  g_deferred_kstack_overflow_n = keep;
  g_deferred_kstack_lock.unlock();
  for (uint32_t i = 0; i < nready; i++) {
    thread_free_kstack(ready[i]);
  }
}

void kstack_init() {
  for (uint32_t i = 0; i < kMaxCpus; i++) {
    void* panic = thread_alloc_kstack();
    if (panic != nullptr) {
      g_cpus[i].panic_sp =
          reinterpret_cast<uint64_t>(panic) + THREAD_KSTACK_SIZE;
    } else {
      g_cpus[i].panic_sp = reinterpret_cast<uint64_t>(
          &g_panic_stacks[i][sizeof g_panic_stacks[i]]);
    }
    g_cpus[i].overflow_sp = 0;
  }
  if (!directmap.hide(stack_guard) ||
      !directmap.is_hidden(
          virt_to_phys(reinterpret_cast<uintptr_t>(stack_guard)))) {
    printf("kstack: boot guard is still mapped\n");
  } else {
    printf("kstack: boot guard hidden\n");
  }
  g_cpus[0].kstack_lo = reinterpret_cast<uint64_t>(stack_base);
  g_cpus[0].kstack_hi = reinterpret_cast<uint64_t>(stack_top);
  /* The boot CPU is already running on this stack. Paint only the unused
   * low part so the live frame and return addresses stay intact. */
  uintptr_t sp = 0;
  __asm__ volatile("mov %0, sp" : "=r"(sp));
  if (sp > reinterpret_cast<uintptr_t>(stack_base) + 256) {
    safety_paint_stack(stack_base,
                       static_cast<size_t>(sp - 256 -
                                           reinterpret_cast<uintptr_t>(stack_base)));
  }
  for (uint32_t i = 0; i < kMaxCpus; i++) {
    safety_paint_stack(g_panic_stacks[i], THREAD_PANIC_STACK_SIZE);
  }
}

void kstack_arm_idle(uint32_t cpu) {
  if (cpu == 0 || cpu >= kMaxCpus || g_idle_stacks[cpu] != nullptr) {
    return;
  }
  void* mem = thread_alloc_kstack();
  if (mem == nullptr) {
    printf("kstack: idle stack %u alloc failed\n", cpu);
    return;
  }
  g_idle_stacks[cpu] = static_cast<uint8_t*>(mem);
  g_cpus[cpu].kstack_lo = reinterpret_cast<uint64_t>(mem);
  g_cpus[cpu].kstack_hi = g_cpus[cpu].kstack_lo + THREAD_KSTACK_SIZE;
}

void thread_arm_io_cancel(Thread& thread, ThreadIoCancelFn fn, void* ctx,
                          uintptr_t tag, bool cancel_on_stop) {
  Thread* t = &thread;
  IrqSave lock;
  t->has_block_result = 0;
  t->io_cancelled = 0;
  t->io_cancel_partial = -1;
  t->io_timed = 0;
  t->io_timeout_result = 0;
  t->io_cancel_force = 0;
  t->io_reply_wait = 0;
  t->io_cancel = fn;
  t->io_cancel_ctx = ctx;
  t->io_cancel_tag = tag;
  t->io_cancel_on_stop = cancel_on_stop ? 1 : 0;
}

void thread_apply_sock_timeout() {
  Thread* t = scheduler.current;
  if (t == nullptr || t->sock_timeout_us <= 0) {
    return;
  }
  t->io_timed = 1;
  t->io_timeout_result = -static_cast<int64_t>(DAVEOS_EAGAIN);
  scheduler.sleep_current(sock_timeout_ticks(t->sock_timeout_us));
}

void thread_complete_io(Thread& thread, int64_t result) {
  Thread* t = &thread;
  IrqSave lock;
  /* Timeout completion leaves the cancel hook armed so the waiter can
   * detach from the socket/pipe after waking in thread context. */
  const bool timeout =
      t->io_timed != 0 && result == t->io_timeout_result;
  if (!timeout) {
    t->io_cancel = nullptr;
    t->io_cancel_ctx = nullptr;
    t->io_cancel_tag = 0;
    t->io_cancel_on_stop = 0;
  }
  t->io_timed = 0;
  t->io_reply_wait = 0;
  t->block_result = result;
  t->has_block_result = 1;
  if (t->sp != nullptr && trap_from_el0(t->sp)) {
    t->sp->x[0] = static_cast<uint64_t>(result);
  }
}

bool thread_cancel_io(Thread& thread, int64_t* partial_out) {
  Thread* t = &thread;
  ThreadIoCancelFn fn = nullptr;
  void* ctx = nullptr;
  {
    IrqSave lock;
    fn = t->io_cancel;
    ctx = t->io_cancel_ctx;
    if (fn == nullptr) {
      if (partial_out != nullptr) {
        *partial_out = -1;
      }
      return false;
    }
  }
  int64_t partial = -1;
  bool cancelled = fn(t, ctx, &partial);
  {
    IrqSave lock;
    /* A held socket RPC stays armed so exit or timeout can still cancel it. */
    if (!cancelled && t->io_cancel == fn && t->io_cancel_ctx == ctx &&
        !t->has_block_result) {
      if (partial_out != nullptr) {
        *partial_out = -1;
      }
      return false;
    }
    if (t->io_cancel == fn && t->io_cancel_ctx == ctx) {
      t->io_cancel = nullptr;
      t->io_cancel_ctx = nullptr;
      t->io_cancel_tag = 0;
      t->io_cancel_on_stop = 0;
      t->io_timed = 0;
    }
  }
  if (partial_out != nullptr) {
    *partial_out = partial;
  }
  return cancelled;
}

int64_t thread_wait_io() {
  Thread* t = scheduler.current;
  if (t == nullptr) {
    return -1;
  }
  TrapFrame* saved_user_tf = t->user_tf;
  auto restore_sp = [&]() {
    if (saved_user_tf != nullptr) {
      IrqSave lock;
      t->sp = saved_user_tf;
    }
  };
  for (;;) {
    bool done = false;
    int64_t done_res = 0;
    bool stop_cancelled = false;
    int64_t stop_partial = -1;
    {
      IrqSave lock;
      if (t->has_block_result) {
        done = true;
        done_res = t->block_result;
        t->has_block_result = 0;
      } else if (t->io_cancelled) {
        stop_cancelled = true;
        stop_partial = t->io_cancel_partial;
        t->io_cancelled = 0;
        t->io_cancel_partial = -1;
      }
    }
    if (done) {
      scheduler.unpark_current();
      restore_sp();
      if (t->io_cancel != nullptr) {
        (void)thread_cancel_io(*t);
      }
      return done_res;
    }
    if (stop_cancelled) {
      scheduler.unpark_current();
      restore_sp();
      return stop_partial > 0 ? stop_partial : -DAVEOS_EINTR;
    }
    bool kicked = false;
    {
      IrqSave lock;
      kicked = t->kicked != 0;
      t->kicked = 0;
      if (kicked) {
        t->kick_eintr = 1;
      }
    }
    /* A thread asked to exit is only resumed here to unwind. */
    if (!t->io_reply_wait &&
        (kicked || (t->uflags & THREAD_UF_EXIT_REQ) != 0 ||
         Process::has_actionable_signal())) {
      scheduler.unpark_current();
      int64_t partial = -1;
      if (thread_cancel_io(*t, &partial)) {
        restore_sp();
        return partial > 0 ? partial : -DAVEOS_EINTR;
      }
      /* Normal completion won the race before cancel_io could detach us. */
      int64_t res = -1;
      bool finished = false;
      {
        IrqSave lock;
        if (t->has_block_result) {
          res = t->block_result;
          t->has_block_result = 0;
          finished = true;
        } else if (t->io_cancel != nullptr) {
          /* The socket RPC is still in flight. Wait for its reply so a
           * completed write is not reported as EINTR and retried. */
          t->io_reply_wait = 1;
        }
      }
      if (finished) {
        restore_sp();
        return res;
      }
      if (t->io_reply_wait) {
        continue;
      }
      restore_sp();
      return res;
    }
    bool park_now = false;
    {
      IrqSave lock;
      if (!t->has_block_result && !t->io_cancelled &&
          (t->io_reply_wait ||
           (t->kicked == 0 && (t->uflags & THREAD_UF_EXIT_REQ) == 0 &&
            !Process::has_actionable_signal()))) {
        if (t->state == THREAD_RUNNING) {
          if (t->io_timed) {
            int32_t rem = static_cast<int32_t>(t->wake_tick - scheduler.ticks);
            if (rem <= 0) {
              t->addr_wait_addr = 0;
              t->io_cancel_force = 1;
              thread_complete_io(*t, t->io_timeout_result);
              continue;
            }
            scheduler.sleep_current(static_cast<uint32_t>(rem));
          } else {
            t->state = THREAD_WAITING;
          }
        }
        park_now = true;
      }
    }
    if (park_now) {
      thread_block();
    }
  }
}

namespace {

/*
 * Global C++ constructors do not run from boot.S, so the sleep queue is
 * heap-allocated in Scheduler::init().
 */
std::multimap<uint32_t, Thread*>* sleep_by_tick;

/* Linux kernel/sched/loadavg.h: 11-bit fixed point, sampled every 5s. */
constexpr uint64_t k_fshift = 11;
constexpr uint64_t k_fixed_1 = uint64_t{1} << k_fshift;
constexpr uint32_t k_load_period = 500; /* 5s at 100 Hz */
constexpr uint64_t k_exp_1 = 1884;      /* 1/exp(5s/1min) */
constexpr uint64_t k_exp_5 = 2014;
constexpr uint64_t k_exp_15 = 2037;

uint64_t decay_load(uint64_t load, uint64_t exp, uint64_t active_fixed) {
  uint64_t neu = load * exp + active_fixed * (k_fixed_1 - exp);
  if (active_fixed >= load) {
    neu += k_fixed_1 - 1;
  }
  return neu / k_fixed_1;
}

void thread_exit() {
  scheduler.mark_unused_current();
  thread_block();
  for (;;) {
  }
}

TicketLock g_sched_ticket;

/* context.S: CPU_SWITCH_PREV, THREAD_ON_CPU, stack bounds, panic stack. */
static_assert(offsetof(CpuLocal, index) == 0);
static_assert(offsetof(CpuLocal, current) == 40);
static_assert(offsetof(CpuLocal, switch_prev) == 56);
static_assert(offsetof(CpuLocal, kstack_lo) == 64);
static_assert(offsetof(CpuLocal, kstack_hi) == 72);
static_assert(offsetof(CpuLocal, panic_sp) == 80);
static_assert(offsetof(CpuLocal, overflow_sp) == 88);
static_assert(offsetof(CpuLocal, vector_x1) == 96);
static_assert(offsetof(Thread, on_cpu) == 19);
static_assert(offsetof(Thread, kstack) == 64);
static_assert(offsetof(Thread, kstack_size) == 72);

}  // namespace

void Scheduler::sched_lock_acquire() {
  CpuLocal* cpu = this_cpu();
  if (cpu->sched_depth != 0) {
    cpu->sched_depth++;
    return;
  }
  uint64_t flags = cpu_irq_save();
  g_sched_ticket.lock();
  cpu = this_cpu();
  cpu->sched_depth = 1;
  cpu->sched_irq_flags = flags;
}

void Scheduler::sched_lock_release() {
  CpuLocal* cpu = this_cpu();
  if (cpu->sched_depth == 0) {
    return;
  }
  cpu->sched_depth--;
  if (cpu->sched_depth == 0) {
    g_sched_ticket.unlock();
    cpu_irq_restore(cpu->sched_irq_flags);
  }
}

void Scheduler::sched_lock_release_keep_irqs_off() {
  CpuLocal* cpu = this_cpu();
  if (cpu->sched_depth == 0) {
    return;
  }
  cpu->sched_depth--;
  if (cpu->sched_depth == 0) {
    g_sched_ticket.unlock();
  }
}

bool Scheduler::eligible(const Thread* t, uint32_t cpu) const {
  if (t == nullptr || thread_is_idle(t) || cpu >= kMaxCpus) {
    return false;
  }
  if (cpu >= g_cpu_count || g_cpus[cpu].online == 0) {
    return false;
  }
  uint64_t aff = t->affinity == 0 ? ~uint64_t{0} : t->affinity;
  return (aff & (1ull << cpu)) != 0;
}

/* Ready/sleep helpers require the scheduler lock. */

/* Another CPU may still be on |t|'s kernel stack until on_cpu clears. */
bool Scheduler::runnable_on(const Thread* t, uint32_t cpu) const {
  return !t->ptrace_frozen && eligible(t, cpu) &&
         (t->on_cpu == 0 || t->on_cpu == cpu + 1);
}

/* Highest-priority thread on |cpu|'s own queue that may run there. */
Thread* Scheduler::peek_local(uint32_t cpu) const {
  const CpuLocal* rq = &g_cpus[cpu];
  uint64_t mask = rq->ready_mask;
  while (mask != 0) {
    int p = __builtin_ctzll(mask);
    for (Thread* t = rq->ready_heads[p]; t != nullptr; t = t->ready_next) {
      if (runnable_on(t, cpu)) {
        return t;
      }
    }
    mask &= ~(1ull << p);
  }
  return nullptr;
}

/* Best thread on another CPU's queue that |cpu| may take. */
Thread* Scheduler::peek_steal(uint32_t cpu) const {
  Thread* best = nullptr;
  for (uint32_t i = 0; i < g_cpu_count; i++) {
    if (i == cpu) {
      continue;
    }
    const CpuLocal* rq = &g_cpus[i];
    uint64_t mask = rq->ready_mask;
    while (mask != 0) {
      int p = __builtin_ctzll(mask);
      if (best != nullptr && p >= best->priority) {
        break;
      }
      Thread* found = nullptr;
      for (Thread* t = rq->ready_heads[p]; t != nullptr; t = t->ready_next) {
        if (runnable_on(t, cpu)) {
          found = t;
          break;
        }
      }
      if (found != nullptr) {
        best = found;
        break;
      }
      mask &= ~(1ull << p);
    }
  }
  return best;
}

/* Some queued thread may run on |cpu|, perhaps once on_cpu clears. */
bool Scheduler::has_work(uint32_t cpu) const {
  for (uint32_t i = 0; i < g_cpu_count; i++) {
    const CpuLocal* rq = &g_cpus[i];
    uint64_t mask = rq->ready_mask;
    while (mask != 0) {
      int p = __builtin_ctzll(mask);
      for (Thread* t = rq->ready_heads[p]; t != nullptr; t = t->ready_next) {
        if (!t->ptrace_frozen && eligible(t, cpu)) {
          return true;
        }
      }
      mask &= ~(1ull << p);
    }
  }
  return false;
}

Thread* Scheduler::pop_next(uint32_t cpu) {
  Thread* t = peek_local(cpu);
  if (t == nullptr) {
    t = peek_steal(cpu);
  }
  if (t == nullptr) {
    return &this_cpu()->idle;
  }
  ready_remove(t);
  return t;
}

/*
 * CPU where |t| would wait behind the fewest threads of its priority or
 * better. Ties stay on the CPU it last ran on, then go to the least busy.
 */
uint32_t Scheduler::pick_runqueue(const Thread* t) const {
  uint32_t best = kMaxCpus;
  uint32_t best_ahead = ~0u;
  uint32_t best_total = ~0u;
  for (uint32_t i = 0; i < g_cpu_count; i++) {
    if (!eligible(t, i)) {
      continue;
    }
    const CpuLocal* cpu = &g_cpus[i];
    uint32_t ahead = 0;
    uint32_t total = cpu->nr_ready;
    const Thread* cur = cpu->current;
    if (cur != nullptr && cur != t && !thread_is_idle(cur)) {
      total++;
      if (cur->priority <= t->priority) {
        ahead++;
      }
    }
    uint64_t mask = cpu->ready_mask;
    while (mask != 0) {
      int p = __builtin_ctzll(mask);
      if (p > t->priority) {
        break;
      }
      for (Thread* q = cpu->ready_heads[p]; q != nullptr; q = q->ready_next) {
        ahead++;
      }
      mask &= ~(1ull << p);
    }
    bool better = false;
    if (ahead != best_ahead) {
      better = ahead < best_ahead;
    } else if (i == t->last_cpu || best == t->last_cpu) {
      better = i == t->last_cpu;
    } else {
      better = total < best_total;
    }
    if (better) {
      best = i;
      best_ahead = ahead;
      best_total = total;
    }
  }
  return best < kMaxCpus ? best : this_cpu()->index;
}

/* Wake |cpu| if it idles, or if |t| should preempt what it runs. */
void Scheduler::poke_cpu(uint32_t cpu, const Thread* t) {
  if (cpu >= g_cpu_count || g_cpus[cpu].online == 0) {
    return;
  }
  const Thread* cur = g_cpus[cpu].current;
  if (g_cpus[cpu].idle_flag != 0 || cur == nullptr || thread_is_idle(cur) ||
      t->priority < cur->priority) {
    g_cpus[cpu].need_resched = 1;
    if (cpu != this_cpu()->index) {
      Intc::send_ipi(cpu, 0);
    }
  }
}

void Scheduler::rq_insert(uint32_t cpu, Thread* t) {
  CpuLocal* rq = &g_cpus[cpu];
  uint8_t p = t->priority;
  t->ready_next = nullptr;
  t->rq_cpu = static_cast<uint8_t>(cpu);
  if (rq->ready_tails[p] != nullptr) {
    rq->ready_tails[p]->ready_next = t;
  } else {
    rq->ready_heads[p] = t;
  }
  rq->ready_tails[p] = t;
  rq->ready_mask |= (1ull << p);
  rq->nr_ready++;
}

void Scheduler::ready_add(Thread* t) {
  rq_insert(pick_runqueue(t), t);
}

void Scheduler::ready_remove(Thread* t) {
  if (t == nullptr || t->state != THREAD_READY) {
    return;
  }
  CpuLocal* rq = &g_cpus[t->rq_cpu];
  uint8_t p = t->priority;
  Thread** link = &rq->ready_heads[p];
  while (*link != nullptr) {
    if (*link == t) {
      *link = t->ready_next;
      if (rq->ready_tails[p] == t) {
        rq->ready_tails[p] = nullptr;
        for (Thread* x = rq->ready_heads[p]; x != nullptr; x = x->ready_next) {
          rq->ready_tails[p] = x;
        }
      }
      if (rq->ready_heads[p] == nullptr) {
        rq->ready_mask &= ~(1ull << p);
      }
      rq->nr_ready--;
      t->ready_next = nullptr;
      return;
    }
    link = &(*link)->ready_next;
  }
}

static bool slice_sharing(const Thread* t) {
  if (t == nullptr || t->proc == nullptr) {
    return false;
  }
  uint32_t pol = t->sched_policy & ~SCHED_RESET_ON_FORK;
  if (pol != SCHED_OTHER && pol != SCHED_RR) {
    return false;
  }
  /* A priority-inheritance boost stays strict until it drops. */
  return t->priority == t->base_priority;
}

/* EL0 tick: a higher priority wins. SCHED_OTHER/RR with an expired slice
 * rotate to the next thread at the same priority, then take a fresh slice. */
Thread* Scheduler::choose_next() {
  uint32_t cpu = this_cpu()->index;
  Thread* best = peek_local(cpu);
  Thread* stolen = peek_steal(cpu);
  if (stolen != nullptr &&
      (best == nullptr || stolen->priority < best->priority)) {
    best = stolen;
  }
  bool cur_ok = current != nullptr && current->state == THREAD_RUNNING &&
                eligible(current, cpu);
  if (cur_ok && best != nullptr && best->priority < current->priority) {
    return best;
  }
  if (cur_ok && slice_sharing(current) && current->slice_left == 0) {
    if (best != nullptr && best->priority == current->priority) {
      return best;
    }
    current->slice_left = sched_slice(current);
  }
  if (cur_ok && (best == nullptr || current->priority <= best->priority)) {
    return current;
  }
  if (best == nullptr) {
    return &this_cpu()->idle;
  }
  return best;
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
      if (t->io_timed) {
        t->addr_wait_addr = 0;
        thread_complete_io(*t, t->io_timeout_result);
      }
      if (t->proc != nullptr && t->proc->state == PROC_STOPPED) {
        t->state = THREAD_WAITING;
        continue;
      }
      if (t->proc != nullptr && CgroupCtl::blocks(t->proc)) {
        t->cg_hold = 1;
        t->state = THREAD_WAITING;
        continue;
      }
      t->cg_hold = 0;
      t->state = THREAD_READY;
      ready_add(t);
      poke_cpu(t->rq_cpu, t);
    }
  }
}

void Scheduler::apply_aspace(Thread* t) {
  if (t->proc != nullptr && t->proc->state == PROC_LIVE &&
      t->proc->as.root != nullptr) {
    Process::current = t->proc;
    t->proc->as.activate();
    cpu_set_user_sp(t->user_sp);
    cpu_set_user_tls(t->user_tls);
    Ptrace::apply_thread_debug(t);
  } else {
    Process::current = nullptr;
    AddrSpace::activate_kernel();
    Ptrace::apply_thread_debug(nullptr);
  }
}

void Scheduler::switch_to(Thread* prev, Thread* next) {
  CpuLocal* cpu = this_cpu();
  const bool switched = prev != nullptr && prev != next;
  uint64_t t0 = 0;
  if (switched) {
    t0 = timer.count();
    KProf::syscall_pause(prev);
    cpu->ctxt++;
    /* Two switches can precede one eret (IRQ preempt, then signal stop).
     * The CPU is still on the first thread's stack, not the second's. */
    if (!thread_is_idle(prev)) {
      if (prev->state != THREAD_UNUSED && cpu->switch_prev == nullptr) {
        cpu->switch_prev = prev;
      } else {
        prev->on_cpu = 0;
      }
    }
    if (cpu->switch_prev == next) {
      cpu->switch_prev = nullptr;
    }
    /* next may come from another CPU: read its frame only after on_cpu. */
    cpu_memory_barrier();
  }
  /* A process that stops itself (job control, a ptrace stop) is already
   * PROC_STOPPED when its thread switches away, and this CPU still holds
   * that thread's user SP and TLS. Without the save the thread resumes on
   * the SP of its previous switch. A thread switched in while its process
   * was stopped never had its user context loaded (apply_aspace), so the
   * CPU's process tells the two apart. */
  if (prev != nullptr && prev->proc != nullptr &&
      (prev->proc->state == PROC_LIVE ||
       (prev->proc->state == PROC_STOPPED &&
        Process::current == prev->proc))) {
    prev->user_sp = cpu_get_user_sp();
    prev->user_tls = cpu_get_user_tls();
  }
  next->state = THREAD_RUNNING;
  if (slice_sharing(next) && next->slice_left == 0) {
    next->slice_left = sched_slice(next);
  }
  next->on_cpu = static_cast<uint8_t>(cpu->index + 1u);
  next->last_cpu = static_cast<uint8_t>(cpu->index);
  current = next;
  if (prev != next) {
    KProf::syscall_resume(next);
  }
  apply_aspace(next);
  reclaim_unused(prev);
  if (switched) {
    uint64_t t1 = timer.count();
    if (t1 >= t0) {
      KProf::add_ctxt_ns(timer.cnt_to_ns(t1 - t0));
    }
  }
}

void Scheduler::reclaim_unused(Thread* t) {
  if (t == nullptr || thread_is_idle(t) || t->state != THREAD_UNUSED) {
    return;
  }
  free_thread(*t);
}

void Scheduler::mark_unused_current() {
  sched_lock_acquire();
  if (current != nullptr) {
    current->state = THREAD_UNUSED;
  }
  sched_lock_release();
}

void Scheduler::init_idle_cpu(CpuLocal* cpu) {
  if (cpu == nullptr) {
    return;
  }
  /* Runs on the CPU being brought up, so it reads that CPU's own ID regs. */
  cpu_identify(cpu->index);
  cpu_pan_init();
  cpu_pmu_init();
  memset(&cpu->idle, 0, sizeof(Thread));
  cpu->idle.id = THREAD_ID_IDLE;
  cpu->idle.priority = THREAD_PRIO_IDLE;
  cpu->idle.base_priority = THREAD_PRIO_IDLE;
  cpu->idle.state = THREAD_RUNNING;
  cpu->idle.name = "idle";
  cpu->idle.affinity = 1ull << cpu->index;
  cpu->current = &cpu->idle;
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
  trap_init_kernel(f); /* EL1h, IRQs enabled after eret */
  return f;
}

void Scheduler::init() {
  /* Budget one eighth of RAM in kernel stacks. Even at the absolute cap
   * only the pointer table (32 MiB) is reserved, never 4M TCBs. */
  threads_max_ = PhysMem::size_bytes() / (8u * THREAD_KSTACK_SIZE);
  if (threads_max_ < THREAD_MAX_DEFAULT) {
    threads_max_ = THREAD_MAX_DEFAULT;
  } else if (threads_max_ > THREAD_CAP) {
    threads_max_ = THREAD_CAP;
  }
  slots_ = static_cast<Thread**>(malloc(threads_max_ * sizeof(Thread*)));
  contract_assert(slots_ != nullptr);
  sleep_by_tick = new std::multimap<uint32_t, Thread*>();
  ticks = 0;
  started_ = 0;

  g_cpus[0].index = 0;
  g_cpus[0].online = 1;
  init_idle_cpu(&g_cpus[0]);
  /* CPU 0 idles on the boot stack. init_idle_cpu just cleared this. */
  g_cpus[0].idle.kstack = stack_base;
  g_cpus[0].idle.kstack_size =
      static_cast<uint32_t>(stack_top - stack_base);
}

Thread* Scheduler::thread_slot(size_t idx) const {
  return idx < slot_count_ ? slots_[idx] : nullptr;
}

bool Scheduler::is_kernel_thread(const Thread* t) const {
  return t != nullptr && !thread_is_idle(t) && t->state != THREAD_UNUSED &&
         t->proc == nullptr;
}

Thread* Scheduler::alloc_thread() {
  sched_lock_acquire();
  Thread* t = free_list_;
  if (t != nullptr) {
    free_list_ = t->ready_next;
  } else {
    if (slot_count_ == threads_max_) {
      sched_lock_release();
      return nullptr;
    }
    t = new (std::nothrow) Thread;
    if (t == nullptr) {
      sched_lock_release();
      return nullptr;
    }
    t->id = static_cast<uint32_t>(slot_count_);
    slots_[slot_count_++] = t;
  }
  uint32_t id = t->id;
  memset(t, 0, sizeof(*t));
  t->id = id;
  t->state = THREAD_UNUSED;
  t->affinity = ~uint64_t{0};
  sched_lock_release();
  return t;
}

void Scheduler::free_thread(Thread& thread) {
  Thread* t = &thread;
  Mutex::release_thread(t);
  sched_lock_acquire();
  if (thread_is_idle(t)) {
    sched_lock_release();
    return;
  }
  /* A CPU still running this thread, or still on its stack, will write
   * on_cpu and read the trap frame. Recycling the TCB now is a UAF. */
  if (t->on_cpu != 0) {
    CpuLocal* cpu = this_cpu();
    if (cpu->switch_prev != t && cpu->current != t) {
      sched_lock_release();
      return;
    }
  }
  /* Paired with alloc_thread(); TCB returns to the free pool. */
  t->state = THREAD_UNUSED;
  t->proc = nullptr;
  t->sp = nullptr;
  t->ready_next = free_list_;
  free_list_ = t;
  sched_lock_release();
}

KStatus Scheduler::set_threads_max(size_t n) {
  sched_lock_acquire();
  if (n == 0 || n > THREAD_CAP) {
    sched_lock_release();
    return kerr(KError::Inval);
  }
  if (n < slot_count_) {
    /* THREAD_UNUSED alone is insufficient: a caller may still be setting
     * up a newly allocated thread. Only free-list entries can be dropped. */
    size_t disposable = 0;
    for (Thread* t = free_list_; t != nullptr; t = t->ready_next) {
      if (t->id >= n && t->on_cpu == 0) {
        disposable++;
      }
    }
    if (disposable != slot_count_ - n) {
      sched_lock_release();
      return kerr(KError::Inval);
    }
    Thread** link = &free_list_;
    while (*link != nullptr) {
      Thread* t = *link;
      if (t->id >= n) {
        *link = t->ready_next;
        delete t;
      } else {
        link = &t->ready_next;
      }
    }
    slot_count_ = n;
  }
  if (n != threads_max_) {
    auto* resized = static_cast<Thread**>(realloc(slots_, n * sizeof(Thread*)));
    if (resized != nullptr) {
      slots_ = resized;
    } else if (n > threads_max_) {
      sched_lock_release();
      return kerr(KError::Nomem);
    }
    /* On a failed shrink the old allocation is still large enough. */
  }
  threads_max_ = n;
  sched_lock_release();
  return kok();
}

void Scheduler::make_ready(Thread& thread) {
  Thread* t = &thread;
  sched_lock_acquire();
  if (t->proc != nullptr && CgroupCtl::blocks(t->proc)) {
    t->cg_hold = 1;
    t->state = THREAD_WAITING;
    sched_lock_release();
    return;
  }
  t->cg_hold = 0;
  t->state = THREAD_READY;
  ready_add(t);
  poke_cpu(t->rq_cpu, t);
  sched_lock_release();
}

void Scheduler::wake(Thread& thread) {
  Thread* t = &thread;
  sched_lock_acquire();
  /* Early wake for timed poll/select/epoll (thread is on the sleep map). */
  if (t->state == THREAD_SLEEPING && sleep_by_tick != nullptr) {
    for (auto it = sleep_by_tick->begin(); it != sleep_by_tick->end();) {
      if (it->second == t) {
        it = sleep_by_tick->erase(it);
      } else {
        ++it;
      }
    }
    t->state = THREAD_WAITING;
  }
  if (t->state != THREAD_WAITING) {
    sched_lock_release();
    return;
  }
  if (t->proc != nullptr && t->proc->state == PROC_STOPPED) {
    sched_lock_release();
    return;
  }
  if (t->proc != nullptr && CgroupCtl::blocks(t->proc)) {
    t->cg_hold = 1;
    printf("sched: wake pid=%u BLOCKED by cgroup\n",
           t->proc != nullptr ? t->proc->id : 0u);
    sched_lock_release();
    return;
  }
  t->cg_hold = 0;
  t->state = THREAD_READY;
  ready_add(t);
  poke_cpu(t->rq_cpu, t);
  sched_lock_release();
}

void Scheduler::wake_io(Thread& thread) {
  Thread* t = &thread;
  sched_lock_acquire();
  if (t->state == THREAD_SLEEPING && sleep_by_tick != nullptr) {
    for (auto it = sleep_by_tick->begin(); it != sleep_by_tick->end();) {
      if (it->second == t) {
        it = sleep_by_tick->erase(it);
      } else {
        ++it;
      }
    }
    t->state = THREAD_WAITING;
  }
  if (t->state == THREAD_WAITING) {
    t->cg_hold = 0;
    t->state = THREAD_READY;
    ready_add(t);
    poke_cpu(t->rq_cpu, t);
  }
  sched_lock_release();
}

bool Scheduler::freeze_attached(Thread& t) {
  sched_lock_acquire();
  // A remote CPU must first publish its own EL0 registers. A thread
  // holding a kernel mutex must run through its critical section first.
  const bool running = t.state == THREAD_RUNNING;
  const bool safe = !running && !t.owned_mutexes && !t.waiting_mutex &&
                    (t.user_tf || (t.sp && trap_from_el0(t.sp)));
  if (safe) {
    t.ptrace_frozen = true;
  } else if (running && t.on_cpu) {
    Intc::send_ipi(t.on_cpu - 1u, 0);
  }
  sched_lock_release();
  return safe;
}

void Scheduler::resume_attached(Thread& t, bool parked) {
  sched_lock_acquire();
  t.ptrace_frozen = false;
  // A wake or timeout during the stop already queued the task. Conversely,
  // an outstanding read is not completed by detaching its debugger.
  if (t.state == THREAD_READY) {
    poke_cpu(t.rq_cpu, &t);
  } else if (parked && t.state == THREAD_WAITING) {
    wake(t);
  }
  sched_lock_release();
}

void Scheduler::unpark_current() {
  sched_lock_acquire();
  Thread* t = current;
  if (t == nullptr || thread_is_idle(t)) {
    sched_lock_release();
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
  if (t->state != THREAD_DEAD && t->state != THREAD_UNUSED) {
    t->state = THREAD_RUNNING;
  }
  sched_lock_release();
}

void Scheduler::park(Thread& thread) {
  Thread* t = &thread;
  sched_lock_acquire();
  if (thread_is_idle(t) || t == current) {
    sched_lock_release();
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
    sched_lock_release();
    return;
  }
  t->state = THREAD_WAITING;
  sched_lock_release();
}

void Scheduler::unsched(Thread& thread) {
  Thread* t = &thread;
  sched_lock_acquire();
  if (thread_is_idle(t) || t == current) {
    sched_lock_release();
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
  sched_lock_release();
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
  t->kstack = stack;
  t->kstack_size = stack_size;
  t->waiting_mutex = nullptr;
  t->mutex_wait_next = nullptr;
  t->bkl_depth = 1;
  t->sp = init_frame(stack, stack_size, entry, arg);
  make_ready(*t);
  return static_cast<int>(t->id);
}

void Scheduler::reprioritize(Thread& thread, uint8_t effective_prio) {
  Thread* t = &thread;
  sched_lock_acquire();
  uint8_t old_prio = t->priority;
  if (old_prio == effective_prio) {
    sched_lock_release();
    return;
  }
  if (t->state == THREAD_READY) {
    ready_remove(t);
    t->priority = effective_prio;
    ready_add(t);
    poke_cpu(t->rq_cpu, t);
  } else {
    t->priority = effective_prio;
    if (t->state == THREAD_RUNNING && effective_prio > old_prio &&
        t->on_cpu != 0) {
      uint32_t cpu = t->on_cpu - 1u;
      g_cpus[cpu].need_resched = 1;
      if (cpu != this_cpu()->index) {
        Intc::send_ipi(cpu, 0);
      }
    }
  }
  sched_lock_release();
}

void Scheduler::set_affinity(Thread& thread, uint64_t mask) {
  Thread* t = &thread;
  sched_lock_acquire();
  t->affinity = mask;
  if (t->state == THREAD_READY && !eligible(t, t->rq_cpu)) {
    ready_remove(t);
    ready_add(t);
    poke_cpu(t->rq_cpu, t);
  } else if (t->state == THREAD_RUNNING && t->on_cpu != 0 &&
             !eligible(t, t->on_cpu - 1u)) {
    /* An EL0 tick or EL0 syscall exit on that CPU moves it. */
    uint32_t cpu = t->on_cpu - 1u;
    g_cpus[cpu].need_resched = 1;
    if (cpu != this_cpu()->index) {
      Intc::send_ipi(cpu, 0);
    }
  }
  sched_lock_release();
}

uint64_t Scheduler::current_cpu_time_ns(bool whole_process) {
  sched_lock_acquire();
  Thread* t = current;
  const uint64_t charged = whole_process ? t->proc->cpu_ticks : t->uticks + t->sticks;
  sched_lock_release();
  return charged * kCpuTickNs;
}

void Scheduler::account_tick(bool from_el0) {
  CpuLocal* cpu = this_cpu();
  Thread* t = current;
  if (t == nullptr || thread_is_idle(t)) {
    cpu->idle_ticks++;
    return;
  }
  /* Charge ITIMER_VIRTUAL (EL0 only) and ITIMER_PROF (any process tick). */
  if (t->proc != nullptr) {
    t->proc->cpu_ticks++;
    t->proc->tick_itimers(from_el0);
    if (slice_sharing(t) && t->slice_left > 0) {
      t->slice_left--;
    }
    if (slice_sharing(t) && t->slice_left == 0) {
      cpu->need_resched = 1;
    }
  }
  if (t->proc != nullptr && from_el0) {
    cpu->user_ticks++;
    t->uticks++;
    return;
  }
  cpu->system_ticks++;
  t->sticks++;
}

uint32_t Scheduler::runnable_count() const {
  uint32_t n = 0;
  for (size_t i = 0; i < slot_count_; i++) {
    const Thread* t = slots_[i];
    if (t->state == THREAD_READY || t->state == THREAD_RUNNING) {
      n++;
    }
  }
  return n;
}

void Scheduler::catchup_load() {
  if (!started_) {
    return;
  }
  if (!load_inited_) {
    load_stamp_ = ticks;
    load_inited_ = true;
    return;
  }
  uint32_t elapsed = ticks - load_stamp_;
  if (elapsed < k_load_period) {
    return;
  }
  uint32_t samples = elapsed / k_load_period;
  if (samples > 64u) {
    samples = 64u;
  }
  uint32_t tasks = runnable_count();
  uint64_t active = tasks == 0 ? 0 : static_cast<uint64_t>(tasks) * k_fixed_1;
  for (uint32_t i = 0; i < samples; i++) {
    avenrun_[0] = decay_load(avenrun_[0], k_exp_1, active);
    avenrun_[1] = decay_load(avenrun_[1], k_exp_5, active);
    avenrun_[2] = decay_load(avenrun_[2], k_exp_15, active);
  }
  load_stamp_ += samples * k_load_period;
}

void Scheduler::read_cpu_n(uint32_t index, CpuTimes* out) {
  if (out == nullptr) {
    return;
  }
  *out = {};
  if (index >= g_cpu_count) {
    return;
  }
  const CpuLocal* cpu = &g_cpus[index];
  out->user = cpu->user_ticks;
  out->system = cpu->system_ticks;
  out->idle = cpu->idle_ticks;
  out->ctxt = cpu->ctxt;
}

void Scheduler::read_cpu(CpuTimes* out) {
  if (out == nullptr) {
    return;
  }
  sched_lock_acquire();
  catchup_load();
  *out = {};
  for (uint32_t i = 0; i < g_cpu_count; i++) {
    out->user += g_cpus[i].user_ticks;
    out->system += g_cpus[i].system_ticks;
    out->idle += g_cpus[i].idle_ticks;
    out->ctxt += g_cpus[i].ctxt;
  }
  out->load_1 = avenrun_[0];
  out->load_5 = avenrun_[1];
  out->load_15 = avenrun_[2];
  sched_lock_release();
}

bool Scheduler::load_decay_sane() const {
  auto ip = [](uint64_t load) { return load >> k_fshift; };
  auto frac = [](uint64_t load) {
    return ((load & (k_fixed_1 - 1)) * 100) >> k_fshift;
  };
  uint64_t l1 = 0;
  uint64_t l5 = 0;
  uint64_t l15 = 0;
  for (int i = 0; i < 12; i++) {
    l1 = decay_load(l1, k_exp_1, k_fixed_1);
    l5 = decay_load(l5, k_exp_5, k_fixed_1);
    l15 = decay_load(l15, k_exp_15, k_fixed_1);
  }
  return ip(l1) == 0 && frac(l1) >= 58 && frac(l1) <= 68 && ip(l5) == 0 &&
         frac(l5) >= 15 && frac(l5) <= 22 && ip(l15) == 0 && frac(l15) >= 4 &&
         frac(l15) <= 9;
}

void Scheduler::on_tick() {
  sched_lock_acquire();
  if (started_ == 0) {
    sched_lock_release();
    return;
  }
  ticks++;
  account_tick(irq_from_el0());
  CgroupCtl::on_tick(current);
  catchup_load();
  wake_sleepers();
  sched_lock_release();
}

void Scheduler::on_cpu_tick() {
  sched_lock_acquire();
  if (started_ == 0) {
    sched_lock_release();
    return;
  }
  account_tick(irq_from_el0());
  CgroupCtl::charge(current);
  sched_lock_release();
}

uint64_t Scheduler::reschedule_el0(uint64_t sp, bool from_irq_ctx) {
  sched_lock_acquire();
  this_cpu()->need_resched = 0;
  current->sp = reinterpret_cast<TrapFrame*>(sp);

  auto finish = [this](Thread* next) -> uint64_t {
    if (next->has_block_result && next->sp != nullptr &&
        trap_from_el0(next->sp)) {
      next->sp->x[0] = static_cast<uint64_t>(next->block_result);
      next->has_block_result = 0;
    }
    return reinterpret_cast<uint64_t>(next->sp);
  };

  Thread* prev = current;
  Thread* next = prev;
  bool prio_preempt = false;

  uint32_t self = this_cpu()->index;
  if (prev->state == THREAD_DEAD || prev->state == THREAD_UNUSED ||
      (prev->kstack == nullptr && !thread_is_idle(prev))) {
    next = pop_next(self);
  } else if (prev->state == THREAD_RUNNING && prev->proc != nullptr &&
             CgroupCtl::blocks(prev->proc)) {
    prev->cg_hold = 1;
    prev->state = THREAD_WAITING;
    next = pop_next(self);
  } else {
    next = choose_next();
    if (next != prev) {
      /* Strict priority preemption of a running non-idle thread.
       * Same-priority slice rotate and idle handoff are ordinary switches. */
      prio_preempt = prev->state == THREAD_RUNNING && !thread_is_idle(prev) &&
                     !thread_is_idle(next) && next->priority < prev->priority;
      if (!thread_is_idle(next)) {
        ready_remove(next);
      }
      if (prev->state == THREAD_RUNNING) {
        prev->state = THREAD_READY;
        ready_add(prev);
        poke_cpu(prev->rq_cpu, prev);
      }
    }
  }

  bool switched = next != prev;
  if (switched) {
    if (prio_preempt) {
      this_cpu()->preempt++;
    }
    switch_to(prev, next);
  }
  uint64_t ret = finish(current);
  if (switched || from_irq_ctx) {
    sched_lock_release_keep_irqs_off();
  } else {
    sched_lock_release();
  }
  if (switched) {
    kernel_lock.handoff(prev, next, false);
  }
  return ret;
}

uint64_t Scheduler::from_irq(uint64_t sp) {
  /* A tick in EL1 accounts time and defers preemption until the kernel path
   * blocks, yields, or exits back to EL0, so the kernel lock is not dropped
   * on an involuntary preempt. */
  if (started_ == 0) {
    return sp;
  }
  if (this_cpu()->irq_from_el0 == 0) {
    this_cpu()->need_resched = 1;
    return sp;
  }
  return reschedule_el0(sp, /*from_irq_ctx=*/true);
}

uint64_t Scheduler::preempt_el0_exit(uint64_t sp) {
  if (started_ == 0 || this_cpu()->need_resched == 0) {
    return sp;
  }
  return reschedule_el0(sp, /*from_irq_ctx=*/false);
}

uint64_t Scheduler::yield_switch(uint64_t sp) {
  sched_lock_acquire();
  current->sp = reinterpret_cast<TrapFrame*>(sp);
  Thread* prev = current;
  if (!thread_is_idle(prev) && prev->state == THREAD_RUNNING &&
      prev->proc != nullptr && CgroupCtl::blocks(prev->proc)) {
    prev->cg_hold = 1;
    prev->state = THREAD_WAITING;
  }
  if (!thread_is_idle(prev) && prev->state == THREAD_RUNNING &&
      prev->kstack != nullptr) {
    prev->state = THREAD_READY;
    ready_add(prev);
  }
  Thread* next = pop_next(this_cpu()->index);
  bool switched = next != prev;
  if (switched && prev->state == THREAD_READY) {
    poke_cpu(prev->rq_cpu, prev);
  }
  /* sched_yield passes the EL0 SVC frame; prev then resumes in user mode
   * and must not take the kernel lock back. */
  bool in_kernel = trap_from_el0(prev->sp) == 0;
  switch_to(prev, next);
  uint64_t ret = reinterpret_cast<uint64_t>(current->sp);
  sched_lock_release_keep_irqs_off();
  if (switched) {
    kernel_lock.handoff(prev, next, in_kernel);
  }
  return ret;
}

uint64_t Scheduler::block_switch(uint64_t sp) {
  sched_lock_acquire();
  auto* tf = reinterpret_cast<TrapFrame*>(sp);
  current->sp = tf;
  /* Apply IoBlock completion only to an EL0 SVC frame, never EL1 thread_block. */
  if (current->has_block_result && trap_from_el0(tf)) {
    tf->x[0] = static_cast<uint64_t>(current->block_result);
    current->has_block_result = 0;
  }
  /*
   * Woken before park (accept IoBlock completed via connect on another
   * thread). Result is in x[0] (or block_result); return without switching.
   */
  if ((current->state == THREAD_READY || current->state == THREAD_RUNNING) &&
      (current->kstack != nullptr || thread_is_idle(current))) {
    if (current->state == THREAD_READY) {
      ready_remove(current);
      current->state = THREAD_RUNNING;
    }
    sched_lock_release();
    return sp;
  }
  Thread* prev = current;
  bool in_kernel = tf == nullptr || trap_from_el0(tf) == 0;
  Thread* next = pop_next(this_cpu()->index);
  switch_to(prev, next);
  if (current->has_block_result && current->sp != nullptr &&
      trap_from_el0(current->sp)) {
    current->sp->x[0] = static_cast<uint64_t>(current->block_result);
    current->has_block_result = 0;
  }
  uint64_t ret = reinterpret_cast<uint64_t>(current->sp);
  sched_lock_release_keep_irqs_off();
  if (next != prev) {
    kernel_lock.handoff(prev, next, in_kernel);
  }
  return ret;
}

void Scheduler::sleep_current(uint32_t ticks_count) {
  sched_lock_acquire();
  current->wake_tick = ticks + ticks_count;
  current->state = THREAD_SLEEPING;
  sleep_add(current);
  sched_lock_release();
}

void Scheduler::delay(uint32_t ticks_count) {
  if (ticks_count == 0) {
    thread_yield();
    return;
  }

  /* Publish SLEEPING before thread_block saves the frame. */
  sched_lock_acquire();
  current->wake_tick = ticks + ticks_count;
  current->state = THREAD_SLEEPING;
  sleep_add(current);
  sched_lock_release();
  thread_block();
}

void Scheduler::idle_loop() {
  for (;;) {
    /* IRQs stay masked across the empty check and WFI so a wakeup that
     * arrives in that window is pending when WFI runs and is taken after. */
    (void)cpu_irq_save();
    sched_lock_acquire();
    this_cpu()->idle_flag = 1;
    bool work = has_work(this_cpu()->index);
    if (work) {
      this_cpu()->idle_flag = 0;
    }
    sched_lock_release_keep_irqs_off();
    if (!work) {
      cpu_wait_for_interrupt();
    }
    cpu_enable_irqs();
    safety_watchdog_kick();
    if (kSafetyBuild) {
      const void* base = stack_base;
      size_t bytes = static_cast<size_t>(stack_top - stack_base);
      if (this_cpu()->index != 0 && g_idle_stacks[this_cpu()->index] != nullptr) {
        base = g_idle_stacks[this_cpu()->index];
        bytes = THREAD_KSTACK_SIZE;
      }
      size_t used = safety_stack_high_water(base, bytes);
      static size_t last_report[kMaxCpus]{};
      uint32_t cpu = this_cpu()->index;
      if (cpu < kMaxCpus && used > last_report[cpu] + 1024) {
        last_report[cpu] = used;
        printf("safety: cpu%u stack high-water %lu\n", cpu,
               (unsigned long)used);
      }
    }
    if (work) {
      thread_yield();
    }
  }
}

void Scheduler::enter_idle() {
  CpuLocal* cpu = this_cpu();
  cpu->idle.state = THREAD_RUNNING;
  current = &cpu->idle;
  apply_aspace(&cpu->idle);
  idle_loop();
}

void Scheduler::start() {
  smp_bringup();
  started_ = 1;
  cpu_send_event();
  enter_idle();
}

Scheduler scheduler;

extern "C" uint64_t sched_from_irq(uint64_t sp) {
  return scheduler.from_irq(sp);
}

/*
 * EL0 IRQ return: a signal posted to a thread running user code (no syscall)
 * is delivered as the timer hands the CPU back, not only on syscall return.
 */
extern "C" uint64_t irq_deliver_signals(uint64_t sp) {
  TrapFrame* tf = reinterpret_cast<TrapFrame*>(sp);
  if (tf == nullptr || !trap_from_el0(tf) || Process::current == nullptr ||
      scheduler.current == nullptr) {
    return sp;
  }
  if (UThread::exit_if_requested()) {
    return scheduler.block_switch(sp);
  }
  SigDeliver d = Process::deliver_signals(tf);
  if (d == SigDeliver::Exited || d == SigDeliver::Stopped) {
    return scheduler.block_switch(sp);
  }
  return sp;
}

extern "C" uint64_t sched_yield_switch(uint64_t sp) {
  return scheduler.yield_switch(sp);
}

extern "C" uint64_t sched_block_switch(uint64_t sp) {
  return scheduler.block_switch(sp);
}
