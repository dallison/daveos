#include "oom.h"

#include "irqsave.h"
#include "pmm.h"
#include "process.h"
#include "signal.h"
#include "vmm.h"

#include <stdio.h>

namespace oom {
namespace {

uint64_t g_oom_kills = 0;

bool is_protected(const Process* p) {
  if (p == nullptr || p->state != PROC_LIVE) {
    return true;
  }
  if (p->id <= 1) {
    return true;
  }
  if (p->oom_score_adj <= kScoreAdjMin) {
    return true;
  }
  return false;
}

bool is_dying(const Process* p) {
  return p != nullptr &&
         (p->sig_pending & daveos_sig_bit(DAVEOS_SIGKILL)) != 0;
}

size_t resident_pages(Process* p) {
  if (p == nullptr) {
    return 0;
  }
  AddrSpace::Census c{};
  p->as.census(&c);
  return c.local_pages + c.shared_pages + c.table_pages;
}

struct PickState {
  Process* best = nullptr;
  unsigned best_score = 0;
  size_t best_rss = 0;
  bool any_dying = false;
};

void pick_visitor(Process* p, void* arg) {
  auto* st = static_cast<PickState*>(arg);
  if (p == nullptr || p->state != PROC_LIVE) {
    return;
  }
  // CLONE_VM threads share the owner's address space; score the owner once.
  if (p->mm_ && p->mm_->owner != p) {
    return;
  }
  if (is_dying(p)) {
    st->any_dying = true;
    return;
  }
  if (is_protected(p)) {
    return;
  }
  unsigned s = score(p);
  if (s == 0) {
    return;
  }
  size_t rss = resident_pages(p);
  if (s > st->best_score || (s == st->best_score && rss > st->best_rss)) {
    st->best = p;
    st->best_score = s;
    st->best_rss = rss;
  }
}

}  // namespace

unsigned score(Process* p) {
  if (is_protected(p) || is_dying(p)) {
    return 0;
  }
  size_t total = pmm.total_count();
  if (total == 0) {
    return 0;
  }
  size_t rss = resident_pages(p);
  // Base score: RSS fraction of total RAM scaled to [0, 1000], plus adj.
  int64_t points = static_cast<int64_t>((rss * 1000ull) / total);
  points += p->oom_score_adj;
  if (points < 1) {
    return 1;
  }
  if (points > 1000) {
    return 1000;
  }
  return static_cast<unsigned>(points);
}

bool reclaim(Process* requester, const char* reason) {
  PickState st{};
  Process::for_each_alive(pick_visitor, &st);

  // If a victim already has SIGKILL pending, let it finish exiting and
  // releasing its frames rather than killing a second innocent process.
  if (st.any_dying) {
    return true;
  }

  if (st.best == nullptr) {
    printf("oom: Out of memory and no killable process (%s, req pid=%u)\n",
           reason ? reason : "unknown",
           requester ? static_cast<unsigned>(requester->id) : 0u);
    return false;
  }

  uint32_t victim_pid = st.best->id;
  unsigned long long rss_kb =
      static_cast<unsigned long long>(st.best_rss) * (PAGE_SIZE / 1024u);
  printf("oom: Out of memory: Killed process %u (%s) rss=%llu kB score=%u (%s)\n",
         static_cast<unsigned>(victim_pid), st.best->name, rss_kb,
         st.best_score, reason ? reason : "unknown");
  {
    IrqSave lock;
    g_oom_kills++;
  }
  (void)Process::kill(victim_pid, DAVEOS_SIGKILL);
  return true;
}

uint64_t kill_count() {
  IrqSave lock;
  return g_oom_kills;
}

}  // namespace oom
