#include "kprof.h"

#include "thread.h"
#include "timer.h"

#include <stdio.h>
#include <string.h>

namespace {

KProfSnap g_counters{};
uint64_t g_sys_nr[KPROF_SYS_NR_SLOTS]{};
/* Overflow table for NRs >= KPROF_SYS_NR_SLOTS (e.g. DAVEOS_SYS_*). */
constexpr size_t k_overflow_cap = 64;
uint64_t g_ov_nr[k_overflow_cap]{};
uint64_t g_ov_cnt[k_overflow_cap]{};
size_t g_ov_used = 0;
uint64_t g_sys_nr_other = 0; /* untracked overflow spill */

void count_overflow_nr(uint64_t nr) {
  for (size_t i = 0; i < g_ov_used; i++) {
    if (g_ov_nr[i] == nr) {
      g_ov_cnt[i] += 1;
      return;
    }
  }
  if (g_ov_used < k_overflow_cap) {
    g_ov_nr[g_ov_used] = nr;
    g_ov_cnt[g_ov_used] = 1;
    g_ov_used++;
    return;
  }
  g_sys_nr_other += 1;
}

}  // namespace

namespace KProf {

void add_blk_wait_ns(uint64_t ns) { g_counters.blk_wait_ns += ns; }

void add_blk_req(uint64_t bytes) {
  g_counters.blk_reqs += 1;
  g_counters.blk_bytes += bytes;
}

void add_syscall(uint64_t nr, uint64_t ns) {
  g_counters.syscall_ns += ns;
  g_counters.syscall_count += 1;
  if (ns > g_counters.syscall_max_ns) {
    g_counters.syscall_max_ns = ns;
  }
  if (nr < KPROF_SYS_NR_SLOTS) {
    g_sys_nr[nr] += 1;
  } else {
    count_overflow_nr(nr);
  }
}

void add_fault_ns(uint64_t ns) {
  g_counters.fault_ns += ns;
  g_counters.fault_count += 1;
  if (ns > g_counters.fault_max_ns) {
    g_counters.fault_max_ns = ns;
  }
}

void add_ctxt_ns(uint64_t ns) {
  g_counters.ctxt_ns += ns;
  g_counters.ctxt_count += 1;
  if (ns > g_counters.ctxt_max_ns) {
    g_counters.ctxt_max_ns = ns;
  }
}

void syscall_begin(Thread* t, uint64_t nr) {
  if (t == nullptr) {
    return;
  }
  t->sys_prof_active = 1;
  t->sys_prof_nr = nr;
  t->sys_prof_cpu_ticks = 0;
  t->sys_prof_run_t0 = timer.count();
}

void syscall_pause(Thread* t) {
  if (t == nullptr || t->sys_prof_active == 0) {
    return;
  }
  uint64_t now = timer.count();
  if (now >= t->sys_prof_run_t0) {
    t->sys_prof_cpu_ticks += now - t->sys_prof_run_t0;
  }
  t->sys_prof_run_t0 = now;
}

void syscall_resume(Thread* t) {
  if (t == nullptr || t->sys_prof_active == 0) {
    return;
  }
  t->sys_prof_run_t0 = timer.count();
}

void syscall_end(Thread* t) {
  if (t == nullptr || t->sys_prof_active == 0) {
    return;
  }
  syscall_pause(t);
  add_syscall(t->sys_prof_nr, timer.cnt_to_ns(t->sys_prof_cpu_ticks));
  t->sys_prof_active = 0;
}

KProfSnap snapshot() { return g_counters; }

void reset() {
  g_counters = KProfSnap{};
  memset(g_sys_nr, 0, sizeof(g_sys_nr));
  memset(g_ov_nr, 0, sizeof(g_ov_nr));
  memset(g_ov_cnt, 0, sizeof(g_ov_cnt));
  g_ov_used = 0;
  g_sys_nr_other = 0;
}

size_t format(char* buf, size_t buflen) {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  KProfSnap s = g_counters;
  int n = snprintf(
      buf, buflen,
      "blk_wait_ns %llu\n"
      "blk_reqs %llu\n"
      "blk_bytes %llu\n"
      "syscall_ns %llu\n"
      "syscall_count %llu\n"
      "fault_ns %llu\n"
      "fault_count %llu\n",
      static_cast<unsigned long long>(s.blk_wait_ns),
      static_cast<unsigned long long>(s.blk_reqs),
      static_cast<unsigned long long>(s.blk_bytes),
      static_cast<unsigned long long>(s.syscall_ns),
      static_cast<unsigned long long>(s.syscall_count),
      static_cast<unsigned long long>(s.fault_ns),
      static_cast<unsigned long long>(s.fault_count));
  if (n < 0) {
    return 0;
  }
  size_t used = static_cast<size_t>(n);
  if (used >= buflen) {
    buf[buflen - 1] = '\0';
    return buflen - 1;
  }

  /* Top NR counts by frequency (sys_NR <count>). */
  constexpr size_t k_top = 16;
  size_t top_nr[k_top];
  uint64_t top_cnt[k_top];
  size_t ntop = 0;
  for (size_t i = 0; i < KPROF_SYS_NR_SLOTS; i++) {
    uint64_t c = g_sys_nr[i];
    if (c == 0) {
      continue;
    }
    size_t slot = ntop;
    if (ntop < k_top) {
      ntop++;
    } else {
      slot = 0;
      for (size_t j = 1; j < k_top; j++) {
        if (top_cnt[j] < top_cnt[slot]) {
          slot = j;
        }
      }
      if (c <= top_cnt[slot]) {
        continue;
      }
    }
    top_nr[slot] = i;
    top_cnt[slot] = c;
  }
  for (size_t a = 0; a < ntop; a++) {
    for (size_t b = a + 1; b < ntop; b++) {
      if (top_cnt[b] > top_cnt[a]) {
        uint64_t tc = top_cnt[a];
        size_t tn = top_nr[a];
        top_cnt[a] = top_cnt[b];
        top_nr[a] = top_nr[b];
        top_cnt[b] = tc;
        top_nr[b] = tn;
      }
    }
  }
  for (size_t i = 0; i < ntop && used + 1 < buflen; i++) {
    int m = snprintf(buf + used, buflen - used, "sys_%u %llu\n",
                     static_cast<unsigned>(top_nr[i]),
                     static_cast<unsigned long long>(top_cnt[i]));
    if (m < 0) {
      break;
    }
    if (static_cast<size_t>(m) >= buflen - used) {
      buf[buflen - 1] = '\0';
      return buflen - 1;
    }
    used += static_cast<size_t>(m);
  }
  for (size_t i = 0; i < g_ov_used && used + 1 < buflen; i++) {
    int m = snprintf(buf + used, buflen - used, "sys_%llu %llu\n",
                     static_cast<unsigned long long>(g_ov_nr[i]),
                     static_cast<unsigned long long>(g_ov_cnt[i]));
    if (m < 0 || static_cast<size_t>(m) >= buflen - used) {
      buf[buflen - 1] = '\0';
      return buflen - 1;
    }
    used += static_cast<size_t>(m);
  }
  if (g_sys_nr_other != 0 && used + 1 < buflen) {
    int m = snprintf(buf + used, buflen - used, "sys_other %llu\n",
                     static_cast<unsigned long long>(g_sys_nr_other));
    if (m > 0 && static_cast<size_t>(m) < buflen - used) {
      used += static_cast<size_t>(m);
    }
  }
  if (used + 1 < buflen) {
    int m = snprintf(buf + used, buflen - used, "# write \"reset\" to clear\n");
    if (m > 0 && static_cast<size_t>(m) < buflen - used) {
      used += static_cast<size_t>(m);
    }
  }
  return used;
}

}  // namespace KProf
