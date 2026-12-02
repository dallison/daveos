#include "thread.h"

#include "cgroup.h"
#include "cpu.h"
#include "el0.h"
#include "gic.h"
#include "irq.h"
#include "irqsave.h"
#include "klock.h"
#include "process.h"
#include "ptrace.h"
#include "smp.h"
#include "spinlock.h"
#include "vmm.h"

#include <cstdio>
#include <map>
#include <new>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <utility>

void* thread_alloc_kstack() {
  void* raw = malloc(THREAD_KSTACK_SIZE + THREAD_KSTACK_REDZONE);
  if (raw == nullptr) {
    return nullptr;
  }
  return static_cast<char*>(raw) + THREAD_KSTACK_REDZONE;
}

void thread_free_kstack(void* kstack) {
  if (kstack == nullptr) {
    return;
  }
  free(static_cast<char*>(kstack) - THREAD_KSTACK_REDZONE);
}

void thread_arm_io_cancel(Thread* t, ThreadIoCancelFn fn, void* ctx,
                          uintptr_t tag, bool cancel_on_stop) {
  IrqSave lock;
  t->has_block_result = 0;
  t->io_cancelled = 0;
  t->io_cancel_partial = -1;
  t->io_timed = 0;
  t->io_timeout_result = 0;
  t->io_cancel = fn;
  t->io_cancel_ctx = ctx;
  t->io_cancel_tag = tag;
  t->io_cancel_on_stop = cancel_on_stop ? 1 : 0;
}

void thread_complete_io(Thread* t, int64_t result) {
  IrqSave lock;
  t->io_cancel = nullptr;
  t->io_cancel_ctx = nullptr;
  t->io_cancel_tag = 0;
  t->io_cancel_on_stop = 0;
  t->io_timed = 0;
  t->block_result = result;
  t->has_block_result = 1;
  if (t->sp != nullptr && trap_from_el0(t->sp)) {
    t->sp->x[0] = static_cast<uint64_t>(result);
  }
}

bool thread_cancel_io(Thread* t, int64_t* partial_out) {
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
      return done_res;
    }
    if (stop_cancelled) {
      scheduler.unpark_current();
      restore_sp();
      return stop_partial > 0 ? stop_partial : -DAVEOS_EINTR;
    }
    if (Process::has_actionable_signal()) {
      scheduler.unpark_current();
      int64_t partial = -1;
      if (thread_cancel_io(t, &partial)) {
        restore_sp();
        return partial > 0 ? partial : -DAVEOS_EINTR;
      }
      /* Normal completion won the race before cancel_io could detach us. */
      int64_t res = -1;
      {
        IrqSave lock;
        if (t->has_block_result) {
          res = t->block_result;
          t->has_block_result = 0;
        }
      }
      restore_sp();
      return res;
    }
    bool park_now = false;
    {
      IrqSave lock;
      if (!t->has_block_result && !t->io_cancelled &&
          !Process::has_actionable_signal()) {
        if (t->state == THREAD_RUNNING) {
          if (t->io_timed) {
            int32_t rem = static_cast<int32_t>(t->wake_tick - scheduler.ticks);
            if (rem <= 0) {
              t->addr_wait_addr = 0;
              thread_complete_io(t, t->io_timeout_result);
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

int Scheduler::best_eligible_prio(uint32_t cpu) const {
  uint64_t mask = ready_mask_;
  while (mask != 0) {
    int p = __builtin_ctzll(mask);
    for (Thread* t = ready_heads_[p]; t != nullptr; t = t->ready_next) {
      if (eligible(t, cpu)) {
        return p;
      }
    }
    mask &= ~(1ull << p);
  }
  return -1;
}

Thread* Scheduler::pop_eligible(uint32_t cpu) {
  int p = best_eligible_prio(cpu);
  if (p < 0) {
    return &this_cpu()->idle;
  }
  for (Thread* t = ready_heads_[p]; t != nullptr; t = t->ready_next) {
    if (eligible(t, cpu)) {
      ready_remove(t);
      return t;
    }
  }
  return &this_cpu()->idle;
}

void Scheduler::poke_idle(Thread* t) {
  uint32_t self = this_cpu()->index;
  for (uint32_t i = 0; i < g_cpu_count; i++) {
    if (i == self || g_cpus[i].online == 0 || g_cpus[i].idle_flag == 0) {
      continue;
    }
    if (!eligible(t, i)) {
      continue;
    }
    gic.send_ipi(i, 0);
    return;
  }
}

/* Ready/sleep helpers require the scheduler lock. */

void Scheduler::ready_add(Thread* t) {
  uint8_t p = t->priority;
  t->ready_next = nullptr;
  if (ready_tails_[p] != nullptr) {
    ready_tails_[p]->ready_next = t;
  } else {
    ready_heads_[p] = t;
  }
  ready_tails_[p] = t;
  ready_mask_ |= (1ull << p);
}

void Scheduler::ready_remove_head(uint8_t p) {
  Thread* t = ready_heads_[p];
  ready_heads_[p] = t->ready_next;
  if (ready_heads_[p] == nullptr) {
    ready_tails_[p] = nullptr;
    ready_mask_ &= ~(1ull << p);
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
        ready_mask_ &= ~(1ull << p);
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
  return __builtin_ctzll(ready_mask_);
}

Thread* Scheduler::ready_pop_highest() {
  return pop_eligible(this_cpu()->index);
}

Thread* Scheduler::choose_next() {
  uint32_t cpu = this_cpu()->index;
  int best = best_eligible_prio(cpu);
  bool cur_ok = current != nullptr && current->state == THREAD_RUNNING &&
                eligible(current, cpu);
  if (cur_ok && (best < 0 || static_cast<int>(current->priority) <= best)) {
    return current;
  }
  if (best < 0) {
    return &this_cpu()->idle;
  }
  for (Thread* t = ready_heads_[best]; t != nullptr; t = t->ready_next) {
    if (eligible(t, cpu)) {
      return t;
    }
  }
  return &this_cpu()->idle;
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
        thread_complete_io(t, t->io_timeout_result);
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
      poke_idle(t);
    }
  }
}

void Scheduler::apply_aspace(Thread* t) {
  if (t->proc != nullptr && t->proc->state == PROC_LIVE &&
      t->proc->as.l1 != nullptr) {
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
  if (prev != nullptr && prev != next) {
    this_cpu()->ctxt++;
  }
  if (prev != nullptr && prev->proc != nullptr &&
      prev->proc->state == PROC_LIVE) {
    prev->user_sp = cpu_get_user_sp();
    prev->user_tls = cpu_get_user_tls();
  }
  next->state = THREAD_RUNNING;
  current = next;
  apply_aspace(next);
  reclaim_unused(prev);
}

void Scheduler::reclaim_unused(Thread* t) {
  if (t == nullptr || thread_is_idle(t) || t->state != THREAD_UNUSED) {
    return;
  }
  free_thread(t);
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
  f->spsr = 0x5; /* EL1h, IRQs enabled after eret */
  return f;
}

void Scheduler::init() {
  threads_ = new (std::nothrow) Thread[THREAD_CAP];
  contract_assert(threads_ != nullptr);
  memset(threads_, 0, sizeof(Thread) * THREAD_CAP);
  memset(ready_heads_, 0, sizeof(ready_heads_));
  memset(ready_tails_, 0, sizeof(ready_tails_));
  ready_mask_ = 0;
  free_list_ = nullptr;
  threads_max_ = THREAD_MAX_DEFAULT;
  threads_live_ = 0;
  /* Higher ids first so low ids are allocated first from the stack. */
  for (size_t i = threads_max_; i > 0; i--) {
    size_t idx = i - 1;
    threads_[idx].id = static_cast<uint16_t>(idx);
    threads_[idx].state = THREAD_UNUSED;
    threads_[idx].ready_next = free_list_;
    free_list_ = &threads_[idx];
  }
  for (size_t i = threads_max_; i < THREAD_CAP; i++) {
    threads_[i].id = static_cast<uint16_t>(i);
    threads_[i].state = THREAD_UNUSED;
    threads_[i].ready_next = nullptr;
  }
  sleep_by_tick = new std::multimap<uint32_t, Thread*>();
  ticks = 0;
  started_ = 0;

  g_cpus[0].index = 0;
  g_cpus[0].online = 1;
  init_idle_cpu(&g_cpus[0]);
}

Thread* Scheduler::thread_slot(size_t idx) const {
  if (threads_ == nullptr || idx >= threads_max_) {
    return nullptr;
  }
  return &threads_[idx];
}

bool Scheduler::is_kernel_thread(const Thread* t) const {
  return t != nullptr && !thread_is_idle(t) && t->state != THREAD_UNUSED &&
         t->proc == nullptr;
}

Thread* Scheduler::alloc_thread() {
  sched_lock_acquire();
  Thread* t = free_list_;
  if (t == nullptr) {
    sched_lock_release();
    return nullptr;
  }
  free_list_ = t->ready_next;
  uint16_t id = t->id;
  memset(t, 0, sizeof(*t));
  t->id = id;
  t->state = THREAD_UNUSED;
  t->affinity = ~uint64_t{0};
  threads_live_++;
  sched_lock_release();
  return t;
}

void Scheduler::free_thread(Thread* t) {
  sched_lock_acquire();
  if (thread_is_idle(t)) {
    sched_lock_release();
    return;
  }
  /* Paired with alloc_thread(); TCB returns to the free pool. */
  if (threads_live_ > 0) {
    threads_live_--;
  }
  t->state = THREAD_UNUSED;
  t->proc = nullptr;
  t->sp = nullptr;
  if (t->id < threads_max_) {
    t->ready_next = free_list_;
    free_list_ = t;
  } else {
    t->ready_next = nullptr;
  }
  sched_lock_release();
}

KStatus Scheduler::set_threads_max(size_t n) {
  sched_lock_acquire();
  if (n == 0 || n > THREAD_CAP) {
    sched_lock_release();
    return kerr(KError::Inval);
  }
  if (n < threads_live_) {
    sched_lock_release();
    return kerr(KError::Inval);
  }
  /* Reject if a live TCB sits at or above the new ceiling. */
  for (size_t i = n; i < THREAD_CAP; i++) {
    if (threads_[i].state != THREAD_UNUSED) {
      sched_lock_release();
      return kerr(KError::Inval);
    }
  }
  if (n > threads_max_) {
    for (size_t i = threads_max_; i < n; i++) {
      threads_[i].state = THREAD_UNUSED;
      threads_[i].ready_next = free_list_;
      free_list_ = &threads_[i];
    }
  } else if (n < threads_max_) {
    Thread* kept = nullptr;
    Thread* cur = free_list_;
    while (cur != nullptr) {
      Thread* next = cur->ready_next;
      if (cur->id < n) {
        cur->ready_next = kept;
        kept = cur;
      } else {
        cur->ready_next = nullptr;
      }
      cur = next;
    }
    free_list_ = kept;
  }
  threads_max_ = n;
  sched_lock_release();
  return kok();
}

void Scheduler::make_ready(Thread* t) {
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
  poke_idle(t);
  sched_lock_release();
}

void Scheduler::wake(Thread* t) {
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
  poke_idle(t);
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

void Scheduler::park(Thread* t) {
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

void Scheduler::unsched(Thread* t) {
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
  t->kstack = nullptr;
  t->kstack_size = 0;
  t->waiting_mutex = nullptr;
  t->mutex_wait_next = nullptr;
  t->bkl_depth = 1;
  t->sp = init_frame(stack, stack_size, entry, arg);
  make_ready(t);
  return static_cast<int>(t->id);
}

void Scheduler::reprioritize(Thread* t, uint8_t effective_prio) {
  sched_lock_acquire();
  if (t->priority == effective_prio) {
    sched_lock_release();
    return;
  }
  if (t->state == THREAD_READY) {
    ready_remove(t);
    t->priority = effective_prio;
    ready_add(t);
  } else {
    t->priority = effective_prio;
  }
  sched_lock_release();
}

void Scheduler::account_tick(bool from_el0) {
  CpuLocal* cpu = this_cpu();
  Thread* t = current;
  if (t == nullptr || thread_is_idle(t)) {
    cpu->idle_ticks++;
    return;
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
  if (threads_ == nullptr) {
    return 0;
  }
  uint32_t n = 0;
  for (size_t i = 0; i < threads_max_; i++) {
    const Thread* t = &threads_[i];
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

uint64_t Scheduler::from_irq(uint64_t sp) {
  /* A tick in EL1 accounts time and returns. Kernel paths keep the CPU
   * until they block, yield, or get back to EL0, so the kernel lock is
   * not dropped on an involuntary preempt. */
  if (started_ == 0 || this_cpu()->irq_from_el0 == 0) {
    return sp;
  }

  sched_lock_acquire();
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

  if (prev->state == THREAD_DEAD || prev->state == THREAD_UNUSED) {
    next = ready_pop_highest();
  } else if (prev->state == THREAD_RUNNING && prev->proc != nullptr &&
             CgroupCtl::blocks(prev->proc)) {
    prev->cg_hold = 1;
    prev->state = THREAD_WAITING;
    next = ready_pop_highest();
  } else {
    next = choose_next();
    if (next != prev) {
      if (prev->state == THREAD_RUNNING) {
        prev->state = THREAD_READY;
        ready_add(prev);
        poke_idle(prev);
      }
      if (!thread_is_idle(next)) {
        ready_remove(next);
      }
    }
  }

  bool switched = next != prev;
  if (switched) {
    switch_to(prev, next);
  }
  uint64_t ret = finish(current);
  sched_lock_release_keep_irqs_off();
  if (switched) {
    kernel_lock.handoff(prev, next, false);
  }
  return ret;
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
  if (!thread_is_idle(prev) && prev->state == THREAD_RUNNING) {
    prev->state = THREAD_READY;
    ready_add(prev);
  }
  Thread* next = ready_pop_highest();
  if (prev->state == THREAD_READY) {
    poke_idle(prev);
  }
  bool switched = next != prev;
  switch_to(prev, next);
  uint64_t ret = reinterpret_cast<uint64_t>(current->sp);
  sched_lock_release_keep_irqs_off();
  if (switched) {
    kernel_lock.handoff(prev, next, true);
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
  if (current->state == THREAD_READY || current->state == THREAD_RUNNING) {
    if (current->state == THREAD_READY) {
      ready_remove(current);
      current->state = THREAD_RUNNING;
    }
    sched_lock_release();
    return sp;
  }
  Thread* prev = current;
  bool in_kernel = tf == nullptr || trap_from_el0(tf) == 0;
  Thread* next = ready_pop_highest();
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
    bool work = best_eligible_prio(this_cpu()->index) >= 0;
    if (work) {
      this_cpu()->idle_flag = 0;
    }
    sched_lock_release_keep_irqs_off();
    if (!work) {
      cpu_wait_for_interrupt();
    }
    cpu_enable_irqs();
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
  __asm__ volatile("dsb sy; sev" : : : "memory");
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
