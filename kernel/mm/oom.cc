#include "oom.h"

#include "boot_timer.h"
#include "cgroup.h"
#include "irqsave.h"
#include "pmm.h"
#include "process.h"
#include "signal.h"
#include "thread.h"
#include "vmm.h"

#include <algorithm>
#include <concepts>
#include <inplace_vector>
#include <memory>
#include <stdio.h>
#include <utility>

constinit OomKiller oom_killer;

namespace {

/* A victim blocked in an uninterruptible wait must not stop the killer. */
constexpr uint64_t kVictimNs = 2'000'000'000;
/* Long enough for two victims to get stuck and a third to exit. */
constexpr uint64_t kWaitNs = 5'000'000'000;
/* Ahead of user threads, which may all be spinning on faults. */
constexpr uint8_t kPriority = 8;

struct KstackDeleter {
  void operator()(void* stack) const { thread_free_kstack(stack); }
};
using Kstack = std::unique_ptr<void, KstackDeleter>;

/* The processes sharing one address space (CLONE_VM), from its owner on. */
class Sharers {
 public:
  class Iterator {
   public:
    explicit Iterator(Process* p) : p_(p) {}
    Process& operator*() const { return *p_; }
    Iterator& operator++() {
      p_ = p_->mm_next_;
      return *this;
    }
    bool operator==(const Iterator&) const = default;

   private:
    Process* p_;
  };

  explicit Sharers(Process& owner) : owner_(&owner) {}
  Iterator begin() const { return Iterator(owner_); }
  Iterator end() const { return Iterator(nullptr); }

 private:
  Process* owner_;
};

/* Runs with interrupts off: |fn| must not sleep. */
template <std::invocable<Process&> Fn>
void for_each_process(Fn fn) {
  Process::for_each_alive(
      [](Process* p, void* arg) { (*static_cast<Fn*>(arg))(*p); }, &fn);
}

bool is_alive(const Process& p) {
  return p.state == PROC_LIVE || p.state == PROC_STOPPED;
}

bool is_dying(const Process& p) {
  return p.exiting_ || p.oom_give_up_ns != 0 ||
         (p.sig_pending & daveos_sig_bit(DAVEOS_SIGKILL)) != 0;
}

bool is_protected(const Process& p) {
  return p.id <= 1 || p.service_driver ||
         p.oom_score_adj <= OomKiller::kScoreAdjMin;
}

/* True while some process is on its way out and not overdue. */
bool victim_pending() {
  const uint64_t now = daveos_monotonic_ns();
  bool found = false;
  for_each_process([&](Process& p) {
    if (!is_alive(p) || !is_dying(p)) {
      return;
    }
    if (p.oom_give_up_ns == 0) {
      p.oom_give_up_ns = now + kVictimNs;
    }
    found = found || now < p.oom_give_up_ns;
  });
  return found;
}

/* A process and what killing it is worth. */
class Candidate {
 public:
  Candidate() = default;
  explicit Candidate(Process& p)
      : process_(&p), rss_(resident_pages(p)), score_(score_of(p, rss_)) {}

  /* The process to kill, or an empty candidate. */
  [[nodiscard]] static Candidate pick() {
    Candidate best;
    for_each_process([&](Process& p) {
      if (!eligible(p)) {
        return;
      }
      if (const Candidate c(p); c.beats(best)) {
        best = c;
      }
    });
    return best;
  }

  explicit operator bool() const { return process_ != nullptr; }

  [[nodiscard]] static unsigned score(const Process& p) {
    return score_of(p, resident_pages(p));
  }

  /* Kill every process sharing the address space. */
  void kill(const char* reason) const pre(process_ != nullptr) {
    printf("oom: Out of memory: Killed process %u (%s) rss=%llu kB score=%u (%s)\n",
           static_cast<unsigned>(process_->id), process_->name,
           static_cast<unsigned long long>(rss_) * (PAGE_SIZE / 1024u), score_,
           reason);

    /* The frames come back only when every sharer is gone. Killing one can
     * sleep and free its Process, so collect IDs first. The next request
     * finds any that do not fit. */
    std::inplace_vector<uint32_t, 32> pids;
    const uint64_t give_up = daveos_monotonic_ns() + kVictimNs;
    for (Process& p : Sharers(*process_)) {
      if (pids.size() == pids.capacity()) {
        break;
      }
      p.oom_give_up_ns = give_up;
      CgroupCtl::note_oom_kill(&p);
      pids.push_back(p.id);
    }
    for (const uint32_t pid : pids) {
      /* An earlier kill can sleep long enough for this ID to be reused. */
      if (const Process* p = Process::find(pid);
          p != nullptr && p->oom_give_up_ns == give_up) {
        (void)Process::kill(pid, DAVEOS_SIGKILL);
      }
    }
  }

 private:
  /* CLONE_VM sharers hold one set of frames between them: score it once, and
   * leave it alone if any of them is protected or already going. */
  static bool eligible(Process& p) {
    if (!is_alive(p) || p.mm_ == nullptr || p.mm_->owner != &p) {
      return false;
    }
    for (const Process& q : Sharers(p)) {
      if (is_dying(q) || is_protected(q)) {
        return false;
      }
    }
    return true;
  }

  static size_t resident_pages(const Process& p) {
    AddrSpace::Census c{};
    p.as.census(&c);
    return c.local_pages + c.shared_pages + c.table_pages;
  }

  static unsigned score_of(const Process& p, size_t rss) {
    const size_t total = pmm.total_count();
    if (total == 0) {
      return 0;
    }
    const int64_t points =
        static_cast<int64_t>(rss * 1000ull / total) + p.oom_score_adj;
    return static_cast<unsigned>(std::clamp<int64_t>(points, 1, 1000));
  }

  bool beats(const Candidate& o) const {
    return score_ > o.score_ || (score_ == o.score_ && rss_ > o.rss_);
  }

  Process* process_ = nullptr;
  size_t rss_ = 0;
  unsigned score_ = 0;
};

/* Returns false if nothing can be killed. */
bool kill_one(const char* reason) {
  if (victim_pending()) {
    return true;
  }
  const Candidate victim = Candidate::pick();
  if (!victim) {
    printf("oom: Out of memory and no killable process (%s)\n", reason);
    return false;
  }
  victim.kill(reason);
  return true;
}

}  // namespace

KStatus OomKiller::start() {
  Kstack stack(thread_alloc_kstack());
  if (!stack) {
    return kerr(KError::Nomem);
  }
  auto id = scheduler.create(
      "oom", [](void* self) { static_cast<OomKiller*>(self)->run(); }, this,
      kPriority, stack.get(), THREAD_KSTACK_SIZE);
  if (!id) {
    return kerr(id.error());
  }
  (void)stack.release(); /* the thread has it now */
  return kok();
}

void OomKiller::run() {
  thread_ = scheduler.current;
  for (;;) {
    finish_request(kill_one(next_request()));
  }
}

const char* OomKiller::next_request() {
  IrqSave lock;
  while (reason_ == nullptr) {
    thread_->state = THREAD_WAITING;
    thread_block();
  }
  return std::exchange(reason_, nullptr);
}

void OomKiller::finish_request(bool found_victim) {
  IrqSave lock;
  no_victim_ = !found_victim;
  ++runs_;
}

void OomKiller::request(const char* reason) {
  IrqSave lock;
  reason_ = reason;
  if (thread_ != nullptr && thread_->state == THREAD_WAITING) {
    scheduler.wake(*thread_);
  }
}

bool OomKiller::relieve(const char* reason, bool failed) {
  const Thread& self = *scheduler.current;
  const auto must_exit = [&self] {
    return (self.uflags & THREAD_UF_EXIT_REQ) != 0;
  };
  if (!failed && !pmm.user_short()) {
    /* Something other than frames ran out. Give it a moment to recover. */
    scheduler.delay(1);
    return !must_exit();
  }
  const uint64_t end = daveos_monotonic_ns() + kWaitNs;
  uint32_t seen = runs_;
  request(reason);
  for (;;) {
    scheduler.delay(1);
    if (must_exit()) {
      return false;
    }
    if (runs_ != seen) {
      if (no_victim_) {
        return !pmm.user_short();
      }
      if (!victim_pending()) {
        if (!pmm.user_short()) {
          return true;
        }
        /* Gone, but others took the frames or it got stuck. Go again. */
        seen = runs_;
        request(reason);
      }
    }
    if (daveos_monotonic_ns() > end) {
      return false;
    }
  }
}

unsigned OomKiller::score(const Process& p) {
  if (!is_alive(p) || is_dying(p) || is_protected(p)) {
    return 0;
  }
  return Candidate::score(p);
}

void OomKiller::note_shortage() {
  if (Thread* t = scheduler.current; t != nullptr) {
    t->mem_short = 1;
  }
}

bool OomKiller::may_use_reserve() {
  const Thread* t = scheduler.current;
  if (t == nullptr) {
    return false;
  }
  return t->mem_reserve != 0 ||
         (t->proc != nullptr &&
          (t->proc->service_driver || is_dying(*t->proc)));
}

OomKiller::ReserveScope::ReserveScope() {
  if (Thread* t = scheduler.current; t != nullptr) {
    ++t->mem_reserve;
  }
}

OomKiller::ReserveScope::~ReserveScope() {
  if (Thread* t = scheduler.current; t != nullptr && t->mem_reserve != 0) {
    --t->mem_reserve;
  }
}
