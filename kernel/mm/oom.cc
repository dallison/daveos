#include "oom.h"

#include "boot_timer.h"
#include "cgroup.h"
#include "irqsave.h"
#include "pmm.h"
#include "process.h"
#include "signal.h"
#include "thread.h"
#include "vmm.h"

#include <array>
#include <stdio.h>

namespace oom {
namespace {

/* A victim blocked in an uninterruptible wait must not stop the killer. */
constexpr uint64_t kVictimNs = 2'000'000'000;
/* Long enough for two victims to get stuck and a third to exit. */
constexpr uint64_t kWaitNs = 5'000'000'000;

Thread* g_thread = nullptr;
const char* g_reason = nullptr; /* pending request, or null */
uint32_t g_runs = 0;            /* requests finished */
bool g_no_victim = false;       /* the last run found nothing to kill */

bool is_alive(const Process* p) {
  return p != nullptr && (p->state == PROC_LIVE || p->state == PROC_STOPPED);
}

bool is_dying(const Process* p) {
  return p->exiting_ || p->oom_give_up_ns != 0 ||
         (p->sig_pending & daveos_sig_bit(DAVEOS_SIGKILL)) != 0;
}

bool is_protected(const Process* p) {
  return p->id <= 1 || p->service_driver || p->oom_score_adj <= kScoreAdjMin;
}

size_t resident_pages(const Process* p) {
  AddrSpace::Census c{};
  p->as.census(&c);
  return c.local_pages + c.shared_pages + c.table_pages;
}

unsigned score_of(const Process* p, size_t rss) {
  const size_t total = pmm.total_count();
  if (total == 0) {
    return 0;
  }
  const int64_t points =
      static_cast<int64_t>(rss * 1000ull / total) + p->oom_score_adj;
  return points < 1 ? 1u : points > 1000 ? 1000u : static_cast<unsigned>(points);
}

/* True while some process is on its way out and not overdue. */
bool victim_pending() {
  struct Scan {
    uint64_t now;
    bool found;
  } scan{daveos_monotonic_ns(), false};
  Process::for_each_alive(
      [](Process* p, void* arg) {
        auto* s = static_cast<Scan*>(arg);
        if (!is_alive(p) || !is_dying(p)) {
          return;
        }
        if (p->oom_give_up_ns == 0) {
          p->oom_give_up_ns = s->now + kVictimNs;
        }
        s->found = s->found || s->now < p->oom_give_up_ns;
      },
      &scan);
  return scan.found;
}

struct Pick {
  Process* best = nullptr;
  unsigned score = 0;
  size_t rss = 0;
};

void consider(Process* p, void* arg) {
  auto* pick = static_cast<Pick*>(arg);
  if (!is_alive(p) || p->mm_ == nullptr) {
    return;
  }
  /* CLONE_VM sharers hold one set of frames between them: score it once, and
   * leave it alone if any of them is protected or already going. */
  if (p->mm_->owner != p) {
    return;
  }
  for (Process* q = p; q != nullptr; q = q->mm_next_) {
    if (is_dying(q) || is_protected(q)) {
      return;
    }
  }
  const size_t rss = resident_pages(p);
  const unsigned s = score_of(p, rss);
  if (s > pick->score || (s == pick->score && rss > pick->rss)) {
    *pick = {p, s, rss};
  }
}

/* Returns false if nothing can be killed. */
bool kill_one(const char* reason) {
  if (victim_pending()) {
    return true;
  }
  Pick pick{};
  Process::for_each_alive(consider, &pick);
  if (pick.best == nullptr) {
    printf("oom: Out of memory and no killable process (%s)\n", reason);
    return false;
  }
  printf("oom: Out of memory: Killed process %u (%s) rss=%llu kB score=%u (%s)\n",
         static_cast<unsigned>(pick.best->id), pick.best->name,
         static_cast<unsigned long long>(pick.rss) * (PAGE_SIZE / 1024u),
         pick.score, reason);

  /* The frames come back only when every sharer is gone. Killing one can
   * sleep and free its Process, so collect IDs first. Any beyond the array
   * are still marked, and the next request finds them by themselves. */
  std::array<uint32_t, 32> pids{};
  size_t n = 0;
  const uint64_t give_up = daveos_monotonic_ns() + kVictimNs;
  for (Process* q = pick.best; q != nullptr && n < pids.size(); q = q->mm_next_) {
    q->oom_give_up_ns = give_up;
    CgroupCtl::note_oom_kill(q);
    pids[n++] = q->id;
  }
  for (size_t i = 0; i < n; ++i) {
    /* An earlier kill can sleep long enough for this ID to be reused. */
    if (const Process* q = Process::find(pids[i]);
        q != nullptr && q->oom_give_up_ns == give_up) {
      (void)Process::kill(pids[i], DAVEOS_SIGKILL);
    }
  }
  return true;
}

void killer(void*) {
  g_thread = scheduler.current;
  for (;;) {
    const char* reason;
    {
      IrqSave lock;
      while (g_reason == nullptr) {
        scheduler.current->state = THREAD_WAITING;
        thread_block();
      }
      reason = g_reason;
      g_reason = nullptr;
    }
    const bool found = kill_one(reason);
    IrqSave lock;
    g_no_victim = !found;
    ++g_runs;
  }
}

}  // namespace

KStatus start() {
  void* stack = thread_alloc_kstack();
  if (stack == nullptr) {
    return kerr(KError::Nomem);
  }
  /* Ahead of user threads, which may all be spinning on faults. */
  if (auto id = scheduler.create("oom", killer, nullptr, 8, stack,
                                 THREAD_KSTACK_SIZE);
      !id) {
    thread_free_kstack(stack);
    return kerr(id.error());
  }
  return kok();
}

unsigned score(Process* p) {
  if (!is_alive(p) || is_dying(p) || is_protected(p)) {
    return 0;
  }
  return score_of(p, resident_pages(p));
}

void request(const char* reason) {
  IrqSave lock;
  g_reason = reason;
  if (g_thread != nullptr && g_thread->state == THREAD_WAITING) {
    scheduler.wake(*g_thread);
  }
}

bool relieve(const char* reason, bool failed) {
  Thread* t = scheduler.current;
  if (!failed && !pmm.user_short()) {
    /* Something other than frames ran out. Give it a moment to recover. */
    scheduler.delay(1);
    return (t->uflags & THREAD_UF_EXIT_REQ) == 0;
  }
  const uint64_t end = daveos_monotonic_ns() + kWaitNs;
  uint32_t seen = g_runs;
  request(reason);
  for (;;) {
    scheduler.delay(1);
    if ((t->uflags & THREAD_UF_EXIT_REQ) != 0) {
      return false;
    }
    if (g_runs != seen) {
      if (g_no_victim) {
        return !pmm.user_short();
      }
      if (!victim_pending()) {
        if (!pmm.user_short()) {
          return true;
        }
        /* Gone, but others took the frames or it got stuck. Go again. */
        seen = g_runs;
        request(reason);
      }
    }
    if (daveos_monotonic_ns() > end) {
      return false;
    }
  }
}

void note_shortage() {
  if (Thread* t = scheduler.current; t != nullptr) {
    t->mem_short = 1;
  }
}

bool may_use_reserve() {
  const Thread* t = scheduler.current;
  if (t == nullptr) {
    return false;
  }
  return t->mem_reserve != 0 ||
         (t->proc != nullptr && (t->proc->service_driver || is_dying(t->proc)));
}

ReserveScope::ReserveScope() {
  if (Thread* t = scheduler.current; t != nullptr) {
    ++t->mem_reserve;
  }
}

ReserveScope::~ReserveScope() {
  if (Thread* t = scheduler.current; t != nullptr && t->mem_reserve != 0) {
    --t->mem_reserve;
  }
}

}  // namespace oom
