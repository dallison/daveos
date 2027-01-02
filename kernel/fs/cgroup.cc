#include "cgroup.h"

#include "file.h"
#include "irqsave.h"
#include "ns.h"
#include "process.h"
#include "signal.h"
#include "thread.h"
#include "timer.h"
#include "uaccess.h"
#include "vfs.h"
#include "safety.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string_view>

enum CtlBit : uint32_t {
  kCtlCpu = 1u << 0,
  kCtlCpuset = 1u << 1,
  kCtlIo = 1u << 2,
  kCtlMemory = 1u << 3,
  kCtlPids = 1u << 4,
};
constexpr uint32_t kAllCtl = kCtlCpu | kCtlCpuset | kCtlIo | kCtlMemory | kCtlPids;

/* Matches process.h forward declare; defined outside anon NS. */
struct Cgroup {
  bool used = false;
  bool tomb = false;
  uint64_t io_token = 0;
  Cgroup* parent = nullptr;
  Cgroup* child = nullptr;
  Cgroup* sibling = nullptr;
  char name[32]{};
  Process* members = nullptr;
  uint32_t nr_local = 0;
  uint32_t nr_desc = 0;
  uint32_t nr_descendants = 0;
  uint32_t depth = 0;
  uint32_t max_descendants = UINT32_MAX;
  uint32_t max_depth = UINT32_MAX;
  uint32_t subtree_ctl = 0;
  uint32_t pids_max = UINT32_MAX;
  uint32_t pids_events = 0;
  bool freeze = false;
  bool cpu_limited = false;
  uint32_t quota_ticks = 0;
  uint32_t period_ticks = 100;
  uint32_t remain_ticks = 0;
  uint32_t next_refill = 0;
  uint32_t throttle_since = 0;
  bool throttled = false;
  uint32_t cpu_weight = 100;
  uint32_t cpu_burst_ticks = 0;
  uint64_t usage_ticks = 0;
  uint64_t nr_periods = 0;
  uint64_t nr_throttled = 0;
  uint64_t throttled_ticks = 0;
  uint64_t mem_current = 0;
  uint64_t mem_max = UINT64_MAX;
  uint64_t mem_high = UINT64_MAX;
  uint64_t mem_low = 0;
  uint64_t mem_min = 0;
  uint32_t mem_events_low = 0;
  uint32_t mem_events_high = 0;
  uint32_t mem_events_max = 0;
  uint32_t mem_events_oom = 0;
  uint32_t mem_events_oom_kill = 0;
  bool oom_group = false;
  uint64_t io_rbytes = 0;
  uint64_t io_wbytes = 0;
  uint64_t io_rios = 0;
  uint64_t io_wios = 0;
  uint64_t io_rbps = UINT64_MAX;
  uint64_t io_wbps = UINT64_MAX;
  uint64_t io_riops = UINT64_MAX;
  uint64_t io_wiops = UINT64_MAX;
  uint64_t io_period_rbytes = 0;
  uint64_t io_period_wbytes = 0;
  uint64_t io_period_rios = 0;
  uint64_t io_period_wios = 0;
  uint32_t io_period_tick = 0;
  uint64_t cpuset_cpus = ~uint64_t{0};
};

namespace {

constexpr size_t k_cap = 64;
constexpr uint32_t k_pids_unlimited = UINT32_MAX;
constexpr uint32_t k_default_period_ticks = 100; /* 1s at 100 Hz */
constexpr uint32_t k_us_per_tick = 10000;
constexpr size_t k_name_max = 32;
constexpr size_t k_text = 2048;
constexpr size_t k_write_max = 256;
constexpr uint64_t k_u64_max = UINT64_MAX;

Cgroup g_slots[k_cap];
Cgroup* g_root = nullptr;
bool g_ready = false;

enum class NodeKind : uint8_t {
  Invalid = 0,
  Dir = 1,
  Procs = 2,
  Events = 3,
  Freeze = 4,
  Controllers = 5,
  Subtree = 6,
  Stat = 7,
  MaxDesc = 8,
  MaxDepth = 9,
  Kill = 10,
  Type = 11,
  Threads = 12,
  PidsCurrent = 13,
  PidsMax = 14,
  PidsEvents = 15,
  CpuMax = 16,
  CpuStat = 17,
  CpuWeight = 18,
  CpuWeightNice = 19,
  CpuBurst = 20,
  MemCurrent = 21,
  MemMax = 22,
  MemHigh = 23,
  MemLow = 24,
  MemMin = 25,
  MemEvents = 26,
  MemStat = 27,
  MemOomGroup = 28,
  IoStat = 29,
  IoMax = 30,
  IoWeight = 31,
  CpusetCpus = 32,
  CpusetCpusEff = 33,
  CpusetMems = 34,
  CpusetMemsEff = 35,
};

struct FileEnt {
  const char* name;
  NodeKind kind;
  bool writable;
  uint32_t ctl; /* 0 = core file */
};

constexpr FileEnt k_files[] = {
    {"cgroup.procs", NodeKind::Procs, true, 0},
    {"cgroup.threads", NodeKind::Threads, true, 0},
    {"cgroup.controllers", NodeKind::Controllers, false, 0},
    {"cgroup.subtree_control", NodeKind::Subtree, true, 0},
    {"cgroup.events", NodeKind::Events, false, 0},
    {"cgroup.stat", NodeKind::Stat, false, 0},
    {"cgroup.max.descendants", NodeKind::MaxDesc, true, 0},
    {"cgroup.max.depth", NodeKind::MaxDepth, true, 0},
    {"cgroup.freeze", NodeKind::Freeze, true, 0},
    {"cgroup.kill", NodeKind::Kill, true, 0},
    {"cgroup.type", NodeKind::Type, true, 0},
    {"pids.current", NodeKind::PidsCurrent, false, kCtlPids},
    {"pids.max", NodeKind::PidsMax, true, kCtlPids},
    {"pids.events", NodeKind::PidsEvents, false, kCtlPids},
    {"cpu.max", NodeKind::CpuMax, true, kCtlCpu},
    {"cpu.stat", NodeKind::CpuStat, false, kCtlCpu},
    {"cpu.weight", NodeKind::CpuWeight, true, kCtlCpu},
    {"cpu.weight.nice", NodeKind::CpuWeightNice, true, kCtlCpu},
    {"cpu.max.burst", NodeKind::CpuBurst, true, kCtlCpu},
    {"memory.current", NodeKind::MemCurrent, false, kCtlMemory},
    {"memory.max", NodeKind::MemMax, true, kCtlMemory},
    {"memory.high", NodeKind::MemHigh, true, kCtlMemory},
    {"memory.low", NodeKind::MemLow, true, kCtlMemory},
    {"memory.min", NodeKind::MemMin, true, kCtlMemory},
    {"memory.events", NodeKind::MemEvents, false, kCtlMemory},
    {"memory.stat", NodeKind::MemStat, false, kCtlMemory},
    {"memory.oom.group", NodeKind::MemOomGroup, true, kCtlMemory},
    {"io.stat", NodeKind::IoStat, false, kCtlIo},
    {"io.max", NodeKind::IoMax, true, kCtlIo},
    {"io.weight", NodeKind::IoWeight, true, kCtlIo},
    {"cpuset.cpus", NodeKind::CpusetCpus, true, kCtlCpuset},
    {"cpuset.cpus.effective", NodeKind::CpusetCpusEff, false, kCtlCpuset},
    {"cpuset.mems", NodeKind::CpusetMems, true, kCtlCpuset},
    {"cpuset.mems.effective", NodeKind::CpusetMemsEff, false, kCtlCpuset},
};

constexpr uint32_t k_kind_mask = 0xffu;
constexpr uint32_t k_id_shift = 8;

FsNodeId make_id(NodeKind kind, const Cgroup* cg) {
  uint32_t id = cg == nullptr ? 0 : static_cast<uint32_t>(cg - g_slots);
  return static_cast<FsNodeId>(static_cast<uint32_t>(kind) | (id << k_id_shift));
}

NodeKind kind_of(FsNodeId id) {
  return static_cast<NodeKind>(id & k_kind_mask);
}

Cgroup* cg_of_raw(FsNodeId id) {
  uint32_t idx = id >> k_id_shift;
  if (idx == 0 || idx >= k_cap || !g_slots[idx].used) {
    return nullptr;
  }
  return &g_slots[idx];
}

Cgroup* ns_root() {
  Process* p = Process::current;
  if (p != nullptr && p->ns_.attached() && p->ns_.cgroup &&
      p->ns_.cgroup->root() != nullptr) {
    return p->ns_.cgroup->root();
  }
  return g_root;
}

Cgroup* visible(Cgroup* c) {
  if (c == nullptr) {
    return nullptr;
  }
  Cgroup* root = ns_root();
  if (c == g_root && root != nullptr) {
    return root;
  }
  return c;
}

Cgroup* cg_of(FsNodeId id) { return visible(cg_of_raw(id)); }

const FileEnt* file_of(NodeKind kind) {
  for (const FileEnt& f : k_files) {
    if (f.kind == kind) {
      return &f;
    }
  }
  return nullptr;
}

uint32_t avail_ctl(const Cgroup* c) {
  if (c == nullptr) {
    return 0;
  }
  if (c == g_root) {
    return kAllCtl;
  }
  return c->parent != nullptr ? c->parent->subtree_ctl : 0;
}

bool file_visible(const Cgroup* c, const FileEnt& f) {
  return f.ctl == 0 || (avail_ctl(c) & f.ctl) != 0;
}

bool name_ok(std::string_view name) {
  if (name.empty() || name.size() >= k_name_max || name == "." || name == "..") {
    return false;
  }
  for (char c : name) {
    bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9');
    if (!alnum && c != '.' && c != '_' && c != '-') {
      return false;
    }
  }
  return true;
}

Cgroup* child_named(Cgroup* parent, std::string_view name) {
  if (parent == nullptr) {
    return nullptr;
  }
  for (Cgroup* c = parent->child; c != nullptr; c = c->sibling) {
    if (name == c->name) {
      return c;
    }
  }
  return nullptr;
}

void charge_pids(Cgroup* c) {
  for (Cgroup* a = c; a != nullptr; a = a->parent) {
    a->nr_desc++;
  }
  if (c != nullptr) {
    c->nr_local++;
  }
}

void uncharge_pids(Cgroup* c) {
  for (Cgroup* a = c; a != nullptr; a = a->parent) {
    if (a->nr_desc > 0) {
      a->nr_desc--;
    }
  }
  if (c != nullptr && c->nr_local > 0) {
    c->nr_local--;
  }
}

void charge_mem_tree(Cgroup* c, uint64_t bytes) {
  for (Cgroup* a = c; a != nullptr; a = a->parent) {
    a->mem_current += bytes;
    if (a->mem_high != k_u64_max && a->mem_current > a->mem_high) {
      a->mem_events_high++;
    }
  }
}

void uncharge_mem_tree(Cgroup* c, uint64_t bytes) {
  for (Cgroup* a = c; a != nullptr; a = a->parent) {
    a->mem_current = a->mem_current > bytes ? a->mem_current - bytes : 0;
  }
}

bool room_for(Cgroup* c, Cgroup** hit) {
  for (Cgroup* a = c; a != nullptr; a = a->parent) {
    if (a->pids_max != k_pids_unlimited && a->nr_desc >= a->pids_max) {
      if (hit != nullptr) {
        *hit = a;
      }
      return false;
    }
  }
  return true;
}

bool blocked_cg(const Cgroup* c) {
  for (const Cgroup* a = c; a != nullptr; a = a->parent) {
    if (a->freeze || a->throttled) {
      return true;
    }
  }
  return false;
}

bool subtree_has_current(const Cgroup* c) {
  Thread* cur = scheduler.current;
  Process* p = cur != nullptr ? cur->proc : nullptr;
  if (p == nullptr || p->cg_ == nullptr) {
    return false;
  }
  for (Cgroup* a = p->cg_; a != nullptr; a = a->parent) {
    if (a == c) {
      return true;
    }
  }
  return false;
}

void hold_proc(Process* p) {
  for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
    if (t == scheduler.current) {
      t->cg_hold = 1;
      continue;
    }
    if (t->state == THREAD_READY) {
      t->cg_hold = 1;
      scheduler.park(*t);
    }
  }
}

void release_proc(Process* p) {
  if (blocked_cg(p->cg_)) {
    return;
  }
  for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
    if (t->cg_hold == 0) {
      continue;
    }
    t->cg_hold = 0;
    if (t != scheduler.current && t->state == THREAD_WAITING) {
      scheduler.wake(*t);
    }
  }
}

void walk_procs(Cgroup* c, void (*fn)(Process*)) {
  if (c == nullptr) {
    return;
  }
  for (Process* p = c->members; p != nullptr; p = p->cg_next_) {
    fn(p);
  }
  for (Cgroup* ch = c->child; ch != nullptr; ch = ch->sibling) {
    walk_procs(ch, fn);
  }
}

void hold_subtree(Cgroup* c) { walk_procs(c, hold_proc); }
void release_subtree(Cgroup* c) { walk_procs(c, release_proc); }

uint64_t effective_cpus(const Cgroup* c) {
  uint64_t mask = ~uint64_t{0};
  uint32_t n = g_cpu_count == 0 ? 1u : g_cpu_count;
  if (n < 64) {
    mask = (1ull << n) - 1ull;
  }
  for (const Cgroup* a = c; a != nullptr; a = a->parent) {
    mask &= a->cpuset_cpus;
  }
  return mask == 0 ? 1ull : mask;
}

void apply_cpuset_proc(Process* p) {
  if (p == nullptr) {
    return;
  }
  uint64_t mask = effective_cpus(p->cg_);
  for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
    scheduler.set_affinity(*t, mask);
  }
}

void apply_cpuset_tree(Cgroup* c) { walk_procs(c, apply_cpuset_proc); }

void note_throttled(Cgroup* c) {
  if (c->throttled) {
    return;
  }
  c->throttled = true;
  c->nr_throttled++;
  c->throttle_since = scheduler.ticks;
  hold_subtree(c);
}

void clear_throttle(Cgroup* c) {
  if (!c->throttled) {
    return;
  }
  if (scheduler.ticks >= c->throttle_since) {
    c->throttled_ticks += scheduler.ticks - c->throttle_since;
  }
  c->throttled = false;
  release_subtree(c);
}

void refill_cg(Cgroup* c) {
  if (c->period_ticks == 0) {
    return;
  }
  /* Unlimited cgroups still take the safety ceiling, and that ceiling
   * has to lift at the next period. cpu.max refill is the same edge. */
  const bool safety_ceiling = kSafetyBuild && !c->cpu_limited;
  if (!c->cpu_limited && !safety_ceiling) {
    return;
  }
  if (scheduler.ticks < c->next_refill) {
    return;
  }
  if (c->throttled) {
    clear_throttle(c);
  }
  c->nr_periods++;
  c->next_refill = scheduler.ticks + c->period_ticks;
  if (safety_ceiling) {
    c->usage_ticks = 0;
    return;
  }
  c->remain_ticks = c->quota_ticks + c->cpu_burst_ticks;
  if (c->quota_ticks == 0 && c->cpu_burst_ticks == 0) {
    note_throttled(c);
  }
}

void consume_cg(Cgroup* c) {
  c->usage_ticks++;
  if (kSafetyBuild && !c->cpu_limited && c->period_ticks != 0) {
    uint32_t ceiling = (c->period_ticks * 80u) / 100u;
    if (ceiling == 0) {
      ceiling = 1;
    }
    if (c->usage_ticks % c->period_ticks >= ceiling) {
      note_throttled(c);
      return;
    }
  }
  if (!c->cpu_limited || c->throttled) {
    return;
  }
  if (c->remain_ticks > 0) {
    c->remain_ticks--;
  }
  if (c->remain_ticks == 0) {
    note_throttled(c);
  }
}

void refill_io(Cgroup* c) {
  if (scheduler.ticks < c->io_period_tick + k_default_period_ticks) {
    return;
  }
  c->io_period_rbytes = 0;
  c->io_period_wbytes = 0;
  c->io_period_rios = 0;
  c->io_period_wios = 0;
  c->io_period_tick = scheduler.ticks;
}

bool dest_accepts_procs(const Cgroup* dest) {
  return dest != nullptr && (dest == g_root || dest->subtree_ctl == 0);
}

bool link_member(Process* p, Cgroup* dest) {
  Cgroup* hit = nullptr;
  if (!dest_accepts_procs(dest)) {
    return false;
  }
  if (!room_for(dest, &hit)) {
    if (hit != nullptr) {
      hit->pids_events++;
    }
    return false;
  }
  for (Cgroup* a = dest; a != nullptr; a = a->parent) {
    if (a->mem_max != k_u64_max &&
        a->mem_current + p->commit_bytes() > a->mem_max) {
      a->mem_events_max++;
      return false;
    }
  }
  charge_pids(dest);
  charge_mem_tree(dest, p->commit_bytes());
  p->cg_next_ = dest->members;
  dest->members = p;
  p->cg_ = dest;
  apply_cpuset_proc(p);
  return true;
}

void unlink_member(Process* p) {
  Cgroup* c = p->cg_;
  if (c == nullptr) {
    return;
  }
  Process** link = &c->members;
  while (*link != nullptr && *link != p) {
    link = &(*link)->cg_next_;
  }
  if (*link != nullptr) {
    *link = p->cg_next_;
  }
  p->cg_next_ = nullptr;
  p->cg_ = nullptr;
  uncharge_pids(c);
  uncharge_mem_tree(c, p->commit_bytes());
}

std::string_view trim(const char* data, size_t len) {
  while (len > 0 && (data[0] == ' ' || data[0] == '\t')) {
    data++;
    len--;
  }
  while (len > 0 && (data[len - 1] == '\n' || data[len - 1] == '\r' ||
                     data[len - 1] == ' ' || data[len - 1] == '\t')) {
    len--;
  }
  return std::string_view(data, len);
}

bool parse_u64(std::string_view s, uint64_t* out) {
  if (s.empty() || out == nullptr) {
    return false;
  }
  uint64_t v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') {
      return false;
    }
    uint64_t d = static_cast<uint64_t>(c - '0');
    if (v > (UINT64_MAX - d) / 10) {
      return false;
    }
    v = v * 10 + d;
  }
  *out = v;
  return true;
}

bool parse_limit(std::string_view v, uint64_t* out) {
  if (v == "max") {
    *out = k_u64_max;
    return true;
  }
  return parse_u64(v, out);
}

uint32_t us_to_ticks(uint64_t us) {
  if (us == 0) {
    return 0;
  }
  uint64_t ticks = (us + k_us_per_tick - 1) / k_us_per_tick;
  if (ticks == 0) {
    ticks = 1;
  }
  if (ticks > 1000000ull) {
    ticks = 1000000ull;
  }
  return static_cast<uint32_t>(ticks);
}

size_t append(char* buf, size_t cap, size_t used, const char* s) {
  if (buf == nullptr || used >= cap) {
    return used;
  }
  size_t n = strlen(s);
  if (used + n >= cap) {
    n = cap - used - 1;
  }
  if (n > 0) {
    memcpy(buf + used, s, n);
  }
  used += n;
  buf[used] = '\0';
  return used;
}

void format_limit(char* buf, size_t cap, uint64_t v) {
  if (v == k_u64_max) {
    snprintf(buf, cap, "max\n");
  } else {
    snprintf(buf, cap, "%llu\n", static_cast<unsigned long long>(v));
  }
}

void format_ctl_list(uint32_t mask, char* buf, size_t cap) {
  buf[0] = '\0';
  size_t used = 0;
  auto add = [&](uint32_t bit, const char* name) {
    if ((mask & bit) == 0) {
      return;
    }
    if (used > 0) {
      used = append(buf, cap, used, " ");
    }
    used = append(buf, cap, used, name);
  };
  add(kCtlCpu, "cpu");
  add(kCtlCpuset, "cpuset");
  add(kCtlIo, "io");
  add(kCtlMemory, "memory");
  add(kCtlPids, "pids");
  (void)append(buf, cap, used, "\n");
}

void format_cpumask(uint64_t mask, char* buf, size_t cap) {
  buf[0] = '\0';
  size_t used = 0;
  uint32_t n = g_cpu_count == 0 ? 1u : g_cpu_count;
  bool first = true;
  uint32_t i = 0;
  while (i < n) {
    if ((mask & (1ull << i)) == 0) {
      i++;
      continue;
    }
    uint32_t j = i;
    while (j + 1 < n && (mask & (1ull << (j + 1))) != 0) {
      j++;
    }
    char piece[24];
    if (i == j) {
      snprintf(piece, sizeof(piece), "%s%u", first ? "" : ",", i);
    } else {
      snprintf(piece, sizeof(piece), "%s%u-%u", first ? "" : ",", i, j);
    }
    used = append(buf, cap, used, piece);
    first = false;
    i = j + 1;
  }
  (void)append(buf, cap, used, "\n");
}

bool parse_cpumask(std::string_view v, uint64_t* out) {
  if (out == nullptr) {
    return false;
  }
  uint32_t n = g_cpu_count == 0 ? 1u : g_cpu_count;
  uint64_t mask = 0;
  size_t i = 0;
  while (i < v.size()) {
    while (i < v.size() && (v[i] == ' ' || v[i] == ',')) {
      i++;
    }
    if (i >= v.size()) {
      break;
    }
    uint64_t a = 0;
    if (v[i] < '0' || v[i] > '9') {
      return false;
    }
    while (i < v.size() && v[i] >= '0' && v[i] <= '9') {
      a = a * 10 + static_cast<uint64_t>(v[i] - '0');
      i++;
    }
    uint64_t b = a;
    if (i < v.size() && v[i] == '-') {
      i++;
      b = 0;
      if (i >= v.size() || v[i] < '0' || v[i] > '9') {
        return false;
      }
      while (i < v.size() && v[i] >= '0' && v[i] <= '9') {
        b = b * 10 + static_cast<uint64_t>(v[i] - '0');
        i++;
      }
    }
    if (a > b || b >= n) {
      return false;
    }
    for (uint64_t c = a; c <= b; c++) {
      mask |= 1ull << c;
    }
  }
  if (mask == 0) {
    return false;
  }
  *out = mask;
  return true;
}

uint32_t weight_from_nice(int nice) {
  static constexpr uint32_t k_table[] = {
      88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916,
      9548,  7620,  6100,  4904,  3906,  3121,  2501,  1991,  1586,  1277,
      1024,  820,   655,   526,   423,   335,   272,   215,   172,   137,
      110,   87,    70,    56,    45,    36,    29,    23,    18,    15};
  if (nice < -20) {
    nice = -20;
  }
  if (nice > 19) {
    nice = 19;
  }
  uint32_t linux_w = k_table[nice + 20];
  uint32_t w = (linux_w * 100u + 512u) / 1024u;
  if (w < 1) {
    w = 1;
  }
  if (w > 10000) {
    w = 10000;
  }
  return w;
}

int nice_from_weight(uint32_t weight) {
  int best = 0;
  uint32_t best_d = UINT32_MAX;
  for (int n = -20; n <= 19; n++) {
    uint32_t w = weight_from_nice(n);
    uint32_t d = w > weight ? w - weight : weight - w;
    if (d < best_d) {
      best_d = d;
      best = n;
    }
  }
  return best;
}

size_t format_cg(const Cgroup* c, NodeKind kind, char* buf, size_t cap) {
  if (c == nullptr || buf == nullptr || cap == 0) {
    return 0;
  }
  buf[0] = '\0';
  char line[96];
  switch (kind) {
    case NodeKind::Procs:
    case NodeKind::Threads: {
      size_t used = 0;
      for (Process* p = c->members; p != nullptr; p = p->cg_next_) {
        snprintf(line, sizeof(line), "%u\n", p->id);
        used = append(buf, cap, used, line);
      }
      return used;
    }
    case NodeKind::Controllers:
      format_ctl_list(avail_ctl(c), buf, cap);
      return strlen(buf);
    case NodeKind::Subtree:
      format_ctl_list(c->subtree_ctl, buf, cap);
      return strlen(buf);
    case NodeKind::Events: {
      bool frozen = false;
      for (const Cgroup* a = c; a != nullptr; a = a->parent) {
        if (a->freeze) {
          frozen = true;
          break;
        }
      }
      snprintf(buf, cap, "populated %u\nfrozen %u\n", c->nr_desc > 0 ? 1u : 0u,
               frozen ? 1u : 0u);
      return strlen(buf);
    }
    case NodeKind::Stat:
      snprintf(buf, cap, "nr_descendants %u\nnr_dying_descendants 0\n",
               c->nr_descendants);
      return strlen(buf);
    case NodeKind::MaxDesc:
      if (c->max_descendants == UINT32_MAX) {
        snprintf(buf, cap, "max\n");
      } else {
        snprintf(buf, cap, "%u\n", c->max_descendants);
      }
      return strlen(buf);
    case NodeKind::MaxDepth:
      if (c->max_depth == UINT32_MAX) {
        snprintf(buf, cap, "max\n");
      } else {
        snprintf(buf, cap, "%u\n", c->max_depth);
      }
      return strlen(buf);
    case NodeKind::Freeze:
      snprintf(buf, cap, "%u\n", c->freeze ? 1u : 0u);
      return strlen(buf);
    case NodeKind::Kill:
      snprintf(buf, cap, "0\n");
      return strlen(buf);
    case NodeKind::Type:
      snprintf(buf, cap, "domain\n");
      return strlen(buf);
    case NodeKind::PidsCurrent:
      snprintf(buf, cap, "%u\n", c->nr_desc);
      return strlen(buf);
    case NodeKind::PidsMax:
      if (c->pids_max == k_pids_unlimited) {
        snprintf(buf, cap, "max\n");
      } else {
        snprintf(buf, cap, "%u\n", c->pids_max);
      }
      return strlen(buf);
    case NodeKind::PidsEvents:
      snprintf(buf, cap, "max %u\n", c->pids_events);
      return strlen(buf);
    case NodeKind::CpuMax:
      if (!c->cpu_limited) {
        snprintf(buf, cap, "max %u\n", c->period_ticks * k_us_per_tick);
      } else {
        snprintf(buf, cap, "%u %u\n", c->quota_ticks * k_us_per_tick,
                 c->period_ticks * k_us_per_tick);
      }
      return strlen(buf);
    case NodeKind::CpuStat:
      snprintf(buf, cap,
               "usage_usec %llu\nuser_usec %llu\nsystem_usec 0\n"
               "nr_periods %llu\nnr_throttled %llu\nthrottled_usec %llu\n"
               "nr_bursts 0\nburst_usec 0\n",
               static_cast<unsigned long long>(c->usage_ticks * k_us_per_tick),
               static_cast<unsigned long long>(c->usage_ticks * k_us_per_tick),
               static_cast<unsigned long long>(c->nr_periods),
               static_cast<unsigned long long>(c->nr_throttled),
               static_cast<unsigned long long>(c->throttled_ticks *
                                               k_us_per_tick));
      return strlen(buf);
    case NodeKind::CpuWeight:
      snprintf(buf, cap, "%u\n", c->cpu_weight);
      return strlen(buf);
    case NodeKind::CpuWeightNice:
      snprintf(buf, cap, "%d\n", nice_from_weight(c->cpu_weight));
      return strlen(buf);
    case NodeKind::CpuBurst:
      snprintf(buf, cap, "%u\n", c->cpu_burst_ticks * k_us_per_tick);
      return strlen(buf);
    case NodeKind::MemCurrent:
      snprintf(buf, cap, "%llu\n",
               static_cast<unsigned long long>(c->mem_current));
      return strlen(buf);
    case NodeKind::MemMax:
      format_limit(buf, cap, c->mem_max);
      return strlen(buf);
    case NodeKind::MemHigh:
      format_limit(buf, cap, c->mem_high);
      return strlen(buf);
    case NodeKind::MemLow:
      snprintf(buf, cap, "%llu\n", static_cast<unsigned long long>(c->mem_low));
      return strlen(buf);
    case NodeKind::MemMin:
      snprintf(buf, cap, "%llu\n", static_cast<unsigned long long>(c->mem_min));
      return strlen(buf);
    case NodeKind::MemEvents:
      snprintf(buf, cap, "low %u\nhigh %u\nmax %u\noom %u\noom_kill %u\n",
               c->mem_events_low, c->mem_events_high, c->mem_events_max,
               c->mem_events_oom, c->mem_events_oom_kill);
      return strlen(buf);
    case NodeKind::MemStat:
      snprintf(buf, cap, "anon %llu\nfile 0\nkernel 0\nshmem 0\n",
               static_cast<unsigned long long>(c->mem_current));
      return strlen(buf);
    case NodeKind::MemOomGroup:
      snprintf(buf, cap, "%u\n", c->oom_group ? 1u : 0u);
      return strlen(buf);
    case NodeKind::IoStat:
      snprintf(buf, cap, "8:0 rbytes=%llu wbytes=%llu rios=%llu wios=%llu\n",
               static_cast<unsigned long long>(c->io_rbytes),
               static_cast<unsigned long long>(c->io_wbytes),
               static_cast<unsigned long long>(c->io_rios),
               static_cast<unsigned long long>(c->io_wios));
      return strlen(buf);
    case NodeKind::IoMax: {
      auto one = [&](const char* key, uint64_t v, char* dst, size_t n) {
        if (v == k_u64_max) {
          snprintf(dst, n, "%s=max", key);
        } else {
          snprintf(dst, n, "%s=%llu", key, static_cast<unsigned long long>(v));
        }
      };
      char a[32], b[32], d[32], e[32];
      one("rbps", c->io_rbps, a, sizeof(a));
      one("wbps", c->io_wbps, b, sizeof(b));
      one("riops", c->io_riops, d, sizeof(d));
      one("wiops", c->io_wiops, e, sizeof(e));
      snprintf(buf, cap, "8:0 %s %s %s %s\n", a, b, d, e);
      return strlen(buf);
    }
    case NodeKind::IoWeight:
      snprintf(buf, cap, "default 100\n");
      return strlen(buf);
    case NodeKind::CpusetCpus:
      format_cpumask(c->cpuset_cpus, buf, cap);
      return strlen(buf);
    case NodeKind::CpusetCpusEff:
      format_cpumask(effective_cpus(c), buf, cap);
      return strlen(buf);
    case NodeKind::CpusetMems:
    case NodeKind::CpusetMemsEff:
      snprintf(buf, cap, "0\n");
      return strlen(buf);
    default:
      return 0;
  }
}

KStatus apply_freeze(Cgroup* c, std::string_view v) {
  if (v != "0" && v != "1") {
    return kerr(KError::Inval);
  }
  bool on = v == "1";
  if (on && subtree_has_current(c)) {
    return kerr(KError::Inval);
  }
  c->freeze = on;
  if (on) {
    hold_subtree(c);
  } else {
    release_subtree(c);
  }
  return kok();
}

KStatus apply_pids_max(Cgroup* c, std::string_view v) {
  if (v == "max") {
    c->pids_max = k_pids_unlimited;
    return kok();
  }
  uint64_t n = 0;
  if (!parse_u64(v, &n) || n > UINT32_MAX) {
    return kerr(KError::Inval);
  }
  c->pids_max = static_cast<uint32_t>(n);
  return kok();
}

KStatus apply_cpu_max(Cgroup* c, std::string_view v) {
  uint32_t period = c->period_ticks;
  bool limited = true;
  uint32_t quota = 0;
  if (v == "max") {
    limited = false;
  } else {
    std::string_view quota_s = v;
    std::string_view period_s;
    size_t sp = v.find(' ');
    if (sp != std::string_view::npos) {
      quota_s = v.substr(0, sp);
      period_s = v.substr(sp + 1);
      while (!period_s.empty() && period_s.front() == ' ') {
        period_s.remove_prefix(1);
      }
    }
    if (!period_s.empty()) {
      uint64_t us = 0;
      if (!parse_u64(period_s, &us) || us == 0) {
        return kerr(KError::Inval);
      }
      period = us_to_ticks(us);
      if (period == 0) {
        return kerr(KError::Inval);
      }
    }
    if (quota_s == "max") {
      limited = false;
    } else {
      uint64_t us = 0;
      if (!parse_u64(quota_s, &us)) {
        return kerr(KError::Inval);
      }
      quota = us_to_ticks(us);
    }
  }
  if (c->throttled) {
    clear_throttle(c);
  }
  c->period_ticks = period == 0 ? k_default_period_ticks : period;
  c->cpu_limited = limited;
  c->quota_ticks = quota;
  c->remain_ticks = quota;
  c->next_refill = scheduler.ticks + c->period_ticks;
  if (limited && quota == 0) {
    note_throttled(c);
  }
  return kok();
}

KStatus apply_procs(Cgroup* dest, std::string_view v) {
  uint64_t pid = 0;
  if (!parse_u64(v, &pid) || pid == 0 || pid > UINT32_MAX) {
    return kerr(KError::Inval);
  }
  Process* p = Process::find(static_cast<uint32_t>(pid));
  if (p == nullptr || p->state != PROC_LIVE) {
    return kerr(KError::NotFound);
  }
  if (!dest_accepts_procs(dest)) {
    return kerr(KError::Busy);
  }
  if (p->cg_ == dest) {
    return kok();
  }
  if (p == Process::current && blocked_cg(dest)) {
    return kerr(KError::Inval);
  }
  IrqSave lock;
  Cgroup* src = p->cg_;
  if (src != nullptr) {
    unlink_member(p);
  }
  if (!link_member(p, dest)) {
    if (src != nullptr && !link_member(p, src)) {
      p->cg_ = nullptr;
    }
    return kerr(KError::Again);
  }
  if (blocked_cg(dest)) {
    hold_proc(p);
  } else {
    release_proc(p);
  }
  return kok();
}

uint32_t ctl_bit_of(std::string_view name) {
  if (name == "cpu") {
    return kCtlCpu;
  }
  if (name == "cpuset") {
    return kCtlCpuset;
  }
  if (name == "io") {
    return kCtlIo;
  }
  if (name == "memory") {
    return kCtlMemory;
  }
  if (name == "pids") {
    return kCtlPids;
  }
  return 0;
}

bool child_uses(const Cgroup* c, uint32_t bit) {
  for (Cgroup* ch = c->child; ch != nullptr; ch = ch->sibling) {
    if ((ch->subtree_ctl & bit) != 0) {
      return true;
    }
  }
  return false;
}

KStatus apply_subtree(Cgroup* c, std::string_view v) {
  uint32_t next = c->subtree_ctl;
  size_t i = 0;
  while (i < v.size()) {
    while (i < v.size() && v[i] == ' ') {
      i++;
    }
    if (i >= v.size()) {
      break;
    }
    bool enable = true;
    if (v[i] == '+' || v[i] == '-') {
      enable = v[i] == '+';
      i++;
    }
    size_t start = i;
    while (i < v.size() && v[i] != ' ') {
      i++;
    }
    uint32_t bit = ctl_bit_of(v.substr(start, i - start));
    if (bit == 0) {
      return kerr(KError::Inval);
    }
    if (enable) {
      if ((avail_ctl(c) & bit) == 0) {
        return kerr(KError::Inval);
      }
      if (c != g_root && c->nr_local > 0) {
        return kerr(KError::Busy);
      }
      next |= bit;
    } else {
      if (child_uses(c, bit)) {
        return kerr(KError::Busy);
      }
      next &= ~bit;
    }
  }
  c->subtree_ctl = next;
  return kok();
}

void collect_procs(Cgroup* node, Process** doomed, size_t* n, size_t cap) {
  if (node == nullptr || doomed == nullptr || n == nullptr) {
    return;
  }
  for (Process* p = node->members; p != nullptr; p = p->cg_next_) {
    if (*n < cap) {
      doomed[(*n)++] = p;
    }
  }
  for (Cgroup* ch = node->child; ch != nullptr; ch = ch->sibling) {
    collect_procs(ch, doomed, n, cap);
  }
}

KStatus apply_kill(Cgroup* c, std::string_view v) {
  if (v != "1") {
    return kerr(KError::Inval);
  }
  Process* doomed[64];
  size_t n = 0;
  collect_procs(c, doomed, &n, 64);
  for (size_t i = 0; i < n; i++) {
    (void)Process::kill(doomed[i]->id, DAVEOS_SIGKILL);
  }
  return kok();
}

KStatus apply_io_max(Cgroup* c, std::string_view v) {
  size_t i = 0;
  while (i < v.size() && v[i] != ' ') {
    i++;
  }
  while (i < v.size()) {
    while (i < v.size() && v[i] == ' ') {
      i++;
    }
    if (i >= v.size()) {
      break;
    }
    size_t start = i;
    while (i < v.size() && v[i] != ' ') {
      i++;
    }
    std::string_view tok = v.substr(start, i - start);
    size_t eq = tok.find('=');
    if (eq == std::string_view::npos) {
      return kerr(KError::Inval);
    }
    std::string_view key = tok.substr(0, eq);
    std::string_view val = tok.substr(eq + 1);
    uint64_t n = 0;
    if (!parse_limit(val, &n)) {
      return kerr(KError::Inval);
    }
    if (key == "rbps") {
      c->io_rbps = n;
    } else if (key == "wbps") {
      c->io_wbps = n;
    } else if (key == "riops") {
      c->io_riops = n;
    } else if (key == "wiops") {
      c->io_wiops = n;
    } else {
      return kerr(KError::Inval);
    }
  }
  return kok();
}

KStatus apply_write(FsNodeId id, const char* data, size_t len) {
  Cgroup* c = cg_of(id);
  const FileEnt* f = file_of(kind_of(id));
  if (c == nullptr || f == nullptr || !f->writable || data == nullptr ||
      len > k_write_max || !file_visible(c, *f)) {
    return kerr(KError::Inval);
  }
  std::string_view v = trim(data, len);
  IrqSave lock;
  switch (f->kind) {
    case NodeKind::Freeze:
      return apply_freeze(c, v);
    case NodeKind::PidsMax:
      return apply_pids_max(c, v);
    case NodeKind::CpuMax:
      return apply_cpu_max(c, v);
    case NodeKind::Procs:
    case NodeKind::Threads:
      return apply_procs(c, v);
    case NodeKind::Subtree:
      return apply_subtree(c, v);
    case NodeKind::Kill:
      return apply_kill(c, v);
    case NodeKind::Type:
      return v == "domain" ? kok() : kerr(KError::Inval);
    case NodeKind::MaxDesc: {
      uint64_t n = 0;
      if (!parse_limit(v, &n) || (n != k_u64_max && n > UINT32_MAX)) {
        return kerr(KError::Inval);
      }
      c->max_descendants = n == k_u64_max ? UINT32_MAX : static_cast<uint32_t>(n);
      return kok();
    }
    case NodeKind::MaxDepth: {
      uint64_t n = 0;
      if (!parse_limit(v, &n) || (n != k_u64_max && n > UINT32_MAX)) {
        return kerr(KError::Inval);
      }
      c->max_depth = n == k_u64_max ? UINT32_MAX : static_cast<uint32_t>(n);
      return kok();
    }
    case NodeKind::CpuWeight: {
      uint64_t n = 0;
      if (!parse_u64(v, &n) || n < 1 || n > 10000) {
        return kerr(KError::Inval);
      }
      c->cpu_weight = static_cast<uint32_t>(n);
      return kok();
    }
    case NodeKind::CpuWeightNice: {
      int nice = 0;
      bool neg = false;
      std::string_view s = v;
      if (!s.empty() && s.front() == '-') {
        neg = true;
        s.remove_prefix(1);
      }
      uint64_t n = 0;
      if (!parse_u64(s, &n) || n > 20) {
        return kerr(KError::Inval);
      }
      nice = neg ? -static_cast<int>(n) : static_cast<int>(n);
      if (nice < -20 || nice > 19) {
        return kerr(KError::Inval);
      }
      c->cpu_weight = weight_from_nice(nice);
      return kok();
    }
    case NodeKind::CpuBurst: {
      uint64_t us = 0;
      if (!parse_u64(v, &us)) {
        return kerr(KError::Inval);
      }
      c->cpu_burst_ticks = us_to_ticks(us);
      return kok();
    }
    case NodeKind::MemMax:
      return parse_limit(v, &c->mem_max) ? kok() : kerr(KError::Inval);
    case NodeKind::MemHigh:
      return parse_limit(v, &c->mem_high) ? kok() : kerr(KError::Inval);
    case NodeKind::MemLow: {
      uint64_t n = 0;
      if (!parse_u64(v, &n)) {
        return kerr(KError::Inval);
      }
      c->mem_low = n;
      return kok();
    }
    case NodeKind::MemMin: {
      uint64_t n = 0;
      if (!parse_u64(v, &n)) {
        return kerr(KError::Inval);
      }
      c->mem_min = n;
      return kok();
    }
    case NodeKind::MemOomGroup:
      if (v != "0" && v != "1") {
        return kerr(KError::Inval);
      }
      c->oom_group = v == "1";
      return kok();
    case NodeKind::IoMax:
      return apply_io_max(c, v);
    case NodeKind::IoWeight:
      return kok();
    case NodeKind::CpusetCpus: {
      uint64_t mask = 0;
      if (!parse_cpumask(v, &mask)) {
        return kerr(KError::Inval);
      }
      c->cpuset_cpus = mask;
      apply_cpuset_tree(c);
      return kok();
    }
    case NodeKind::CpusetMems:
      return v == "0" ? kok() : kerr(KError::Inval);
    default:
      return kerr(KError::Inval);
  }
}

KStatus emit_dirent(DaveGuestDirEntry* out, uint32_t type, const char* name) {
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  DaveGuestDirEntry entry{};
  entry.type = type;
  size_t n = strlen(name);
  if (n >= VFS_GUEST_DIR_NAME_MAX) {
    n = VFS_GUEST_DIR_NAME_MAX - 1;
  }
  if (n > 0) {
    memcpy(entry.name, name, n);
  }
  entry.name[n] = '\0';
  *out = entry;
  return kok();
}

Cgroup* alloc_slot() {
  for (size_t i = 1; i < k_cap; i++) {
    if (!g_slots[i].used) {
      Cgroup* c = &g_slots[i];
      const uint64_t next = c->io_token ? c->io_token + k_cap : i;
      *c = Cgroup{};
      c->io_token = next;
      c->used = true;
      c->pids_max = k_pids_unlimited;
      c->period_ticks = k_default_period_ticks;
      c->cpu_weight = 100;
      c->mem_max = k_u64_max;
      c->mem_high = k_u64_max;
      c->io_rbps = k_u64_max;
      c->io_wbps = k_u64_max;
      c->io_riops = k_u64_max;
      c->io_wiops = k_u64_max;
      c->cpuset_cpus = ~uint64_t{0};
      c->max_descendants = UINT32_MAX;
      c->max_depth = UINT32_MAX;
      return c;
    }
  }
  return nullptr;
}

bool depth_ok(Cgroup* parent) {
  uint32_t depth = parent->depth + 1;
  for (Cgroup* a = parent; a != nullptr; a = a->parent) {
    if (a->max_depth != UINT32_MAX && depth - a->depth > a->max_depth) {
      return false;
    }
    if (a->max_descendants != UINT32_MAX &&
        a->nr_descendants >= a->max_descendants) {
      return false;
    }
  }
  return true;
}

}  // namespace

namespace CgroupCtl {

void init() {
  if (g_ready) {
    return;
  }
  memset(g_slots, 0, sizeof(g_slots));
  g_root = alloc_slot();
  if (g_root == nullptr) {
    return;
  }
  memcpy(g_root->name, "", 1);
  g_ready = true;
}

Cgroup* root() {
  init();
  return g_root;
}

bool attach_root(Process* p) {
  init();
  if (p == nullptr || g_root == nullptr || p->cg_ != nullptr) {
    return p != nullptr && p->cg_ != nullptr;
  }
  IrqSave lock;
  return link_member(p, g_root);
}

bool attach_parent(Process* child, const Process* parent) {
  init();
  Cgroup* dest =
      (parent != nullptr && parent->cg_ != nullptr) ? parent->cg_ : g_root;
  return attach_to(child, dest);
}

bool attach_to(Process* p, Cgroup* dest) {
  init();
  if (p == nullptr || dest == nullptr || !dest_accepts_procs(dest)) {
    return false;
  }
  IrqSave lock;
  if (p->cg_ == dest) {
    return true;
  }
  Cgroup* src = p->cg_;
  if (src != nullptr) {
    unlink_member(p);
  }
  if (!link_member(p, dest)) {
    if (src != nullptr) {
      (void)link_member(p, src);
    }
    return false;
  }
  return true;
}

void leave(Process* p) {
  if (p == nullptr || p->cg_ == nullptr) {
    return;
  }
  IrqSave lock;
  unlink_member(p);
}

bool blocks(const Process* p) {
  if (p == nullptr) {
    return false;
  }
  return blocked_cg(p->cg_);
}

void charge(Thread* current) {
  if (!g_ready || current == nullptr || current->proc == nullptr ||
      current->proc->cg_ == nullptr) {
    return;
  }
  for (Cgroup* c = current->proc->cg_; c != nullptr; c = c->parent) {
    consume_cg(c);
  }
}

void on_tick(Thread* current) {
  if (!g_ready) {
    return;
  }
  for (size_t i = 1; i < k_cap; i++) {
    if (g_slots[i].used) {
      refill_cg(&g_slots[i]);
      refill_io(&g_slots[i]);
    }
  }
  charge(current);
}

bool mem_allows(const Process* p, size_t add) {
  if (p == nullptr || p->cg_ == nullptr || add == 0) {
    return true;
  }
  for (Cgroup* c = p->cg_; c != nullptr; c = c->parent) {
    if (c->mem_max != k_u64_max && c->mem_current + add > c->mem_max) {
      c->mem_events_max++;
      return false;
    }
  }
  return true;
}

void mem_delta(Process* p, int64_t delta) {
  if (p == nullptr || p->cg_ == nullptr || delta == 0) {
    return;
  }
  if (delta > 0) {
    charge_mem_tree(p->cg_, static_cast<uint64_t>(delta));
  } else {
    uncharge_mem_tree(p->cg_, static_cast<uint64_t>(-delta));
  }
}

void note_oom_kill(const Process* p) {
  for (Cgroup* c = p != nullptr ? p->cg_ : nullptr; c != nullptr; c = c->parent) {
    c->mem_events_oom_kill++;
  }
}

uint64_t io_token(const Process* p) {
  return p && p->cg_ ? p->cg_->io_token : 0;
}

static Cgroup* io_group() {
  const uint64_t token = scheduler.current ? scheduler.current->io_cgroup_token : 0;
  if (token) {
    auto& slot = g_slots[token % k_cap];
    if (slot.used && slot.io_token == token) return &slot;
  }
  // A cancelled request may outlive both the caller and its cgroup.
  return Process::current ? Process::current->cg_ : nullptr;
}

void note_io(bool write, size_t bytes) {
  for (Cgroup* c = io_group(); c != nullptr; c = c->parent) {
    refill_io(c);
    if (write) {
      c->io_wbytes += bytes;
      c->io_wios++;
      c->io_period_wbytes += bytes;
      c->io_period_wios++;
    } else {
      c->io_rbytes += bytes;
      c->io_rios++;
      c->io_period_rbytes += bytes;
      c->io_period_rios++;
    }
  }
}

bool io_allows(bool write, size_t bytes) {
  for (Cgroup* c = io_group(); c != nullptr; c = c->parent) {
    refill_io(c);
    if (write) {
      if (c->io_wbps != k_u64_max && c->io_period_wbytes + bytes > c->io_wbps &&
          !(c->io_period_wbytes == 0 && bytes > c->io_wbps)) {
        return false;
      }
      if (c->io_wiops != k_u64_max && c->io_period_wios + 1 > c->io_wiops) {
        return false;
      }
    } else {
      if (c->io_rbps != k_u64_max && c->io_period_rbytes + bytes > c->io_rbps &&
          !(c->io_period_rbytes == 0 && bytes > c->io_rbps)) {
        return false;
      }
      if (c->io_riops != k_u64_max && c->io_period_rios + 1 > c->io_riops) {
        return false;
      }
    }
  }
  return true;
}

Cgroup* from_vnode(Vnode* vn) {
  if (vn == nullptr || vn->fs() != &cgroupfs) {
    return nullptr;
  }
  if (kind_of(vn->fs_id()) != NodeKind::Dir) {
    return nullptr;
  }
  return cg_of(vn->fs_id());
}

Cgroup* from_file(File* f) {
  return f != nullptr ? from_vnode(f->vnode()) : nullptr;
}

size_t format_path(const Process* p, char* buf, size_t cap) {
  if (buf == nullptr || cap == 0) {
    return 0;
  }
  buf[0] = '\0';
  if (p == nullptr || p->cg_ == nullptr) {
    memcpy(buf, "/\n", 3);
    return 2;
  }
  Cgroup* stop = g_root;
  if (p->ns_.attached() && p->ns_.cgroup && p->ns_.cgroup->root() != nullptr) {
    stop = p->ns_.cgroup->root();
  }
  Cgroup* chain[16];
  size_t n = 0;
  for (Cgroup* c = p->cg_; c != nullptr && c != stop && n < 16; c = c->parent) {
    chain[n++] = c;
  }
  size_t used = 0;
  if (n == 0) {
    used = append(buf, cap, used, "/");
  } else {
    for (size_t i = n; i > 0; i--) {
      used = append(buf, cap, used, "/");
      used = append(buf, cap, used, chain[i - 1]->name);
    }
  }
  used = append(buf, cap, used, "\n");
  return used;
}

}  // namespace CgroupCtl

CgroupFs cgroupfs;

FsNodeId CgroupFs::root_id() const {
  CgroupCtl::init();
  return make_id(NodeKind::Dir, g_root);
}

KResult<FsNodeId> CgroupFs::lookup_at(FsNodeId dir, std::string_view name) const {
  if (name == ".") {
    return dir;
  }
  Cgroup* raw = cg_of_raw(dir);
  Cgroup* cg = visible(raw);
  if (cg == nullptr) {
    return kerr_t<FsNodeId>(KError::NotFound);
  }
  if (name == "..") {
    if (kind_of(dir) != NodeKind::Dir) {
      return make_id(NodeKind::Dir, raw);
    }
    Cgroup* root = ns_root();
    if (cg == root || cg->parent == nullptr) {
      return make_id(NodeKind::Dir, raw == g_root ? g_root : cg);
    }
    Cgroup* parent = cg->parent;
    if (parent == g_root && root != g_root) {
      return make_id(NodeKind::Dir, g_root);
    }
    return make_id(NodeKind::Dir, parent);
  }
  if (kind_of(dir) != NodeKind::Dir) {
    return kerr_t<FsNodeId>(KError::NotFound);
  }
  for (const FileEnt& f : k_files) {
    if (name == f.name && file_visible(cg, f)) {
      return make_id(f.kind, cg);
    }
  }
  Cgroup* child = child_named(cg, name);
  if (child == nullptr) {
    return kerr_t<FsNodeId>(KError::NotFound);
  }
  return make_id(NodeKind::Dir, child);
}

KStatus CgroupFs::mkdir_at(FsNodeId dir, std::string_view name) {
  if (kind_of(dir) != NodeKind::Dir || !name_ok(name)) {
    return kerr(KError::Inval);
  }
  IrqSave lock;
  Cgroup* parent = cg_of(dir);
  if (parent == nullptr) {
    return kerr(KError::NotFound);
  }
  if (child_named(parent, name) != nullptr) {
    return kerr(KError::Exist);
  }
  if (!depth_ok(parent)) {
    return kerr(KError::Inval);
  }
  Cgroup* c = alloc_slot();
  if (c == nullptr) {
    return kerr(KError::Nomem);
  }
  memcpy(c->name, name.data(), name.size());
  c->name[name.size()] = '\0';
  c->parent = parent;
  c->sibling = parent->child;
  c->depth = parent->depth + 1;
  parent->child = c;
  for (Cgroup* a = parent; a != nullptr; a = a->parent) {
    a->nr_descendants++;
  }
  c->next_refill = scheduler.ticks + c->period_ticks;
  c->io_period_tick = scheduler.ticks;
  return kok();
}

KResult<FsNodeId> CgroupFs::create_file_at(FsNodeId, std::string_view) {
  return kerr_t<FsNodeId>(KError::Inval);
}
KResult<FsNodeId> CgroupFs::create_special_at(FsNodeId, std::string_view,
                                              uint32_t, uint32_t) {
  return kerr_t<FsNodeId>(KError::Inval);
}
KResult<FsNodeId> CgroupFs::create_symlink_at(FsNodeId, std::string_view,
                                              std::string_view) {
  return kerr_t<FsNodeId>(KError::Inval);
}
KStatus CgroupFs::hardlink_at(FsNodeId, std::string_view, FsNodeId) {
  return kerr(KError::Inval);
}

KStatus CgroupFs::unlink_at(FsNodeId dir, std::string_view name) {
  if (kind_of(dir) != NodeKind::Dir) {
    return kerr(KError::Inval);
  }
  IrqSave lock;
  Cgroup* parent = cg_of(dir);
  if (parent == nullptr) {
    return kerr(KError::NotFound);
  }
  Cgroup** link = &parent->child;
  while (*link != nullptr && name != (*link)->name) {
    link = &(*link)->sibling;
  }
  Cgroup* c = *link;
  if (c == nullptr) {
    return kerr(KError::NotFound);
  }
  if (c->child != nullptr || c->nr_local > 0) {
    return kerr(KError::Inval);
  }
  *link = c->sibling;
  for (Cgroup* a = parent; a != nullptr; a = a->parent) {
    if (a->nr_descendants > 0) {
      a->nr_descendants--;
    }
  }
  c->used = false;
  c->tomb = false;
  c->parent = nullptr;
  c->sibling = nullptr;
  c->child = nullptr;
  return kok();
}

KStatus CgroupFs::truncate(FsNodeId, uint32_t) { return kerr(KError::Inval); }
KStatus CgroupFs::set_mode(FsNodeId, uint32_t) { return kerr(KError::Inval); }
KStatus CgroupFs::set_mtime(FsNodeId, int64_t) { return kerr(KError::Inval); }

uint32_t CgroupFs::inode_mode(FsNodeId id) const {
  if (kind_of(id) == NodeKind::Dir) {
    return cg_of(id) != nullptr ? (VFS_S_IFDIR | 0755) : 0;
  }
  const FileEnt* f = file_of(kind_of(id));
  Cgroup* c = cg_of(id);
  if (f == nullptr || c == nullptr || !file_visible(c, *f)) {
    return 0;
  }
  return VFS_S_IFREG | (f->writable ? 0644 : 0444);
}

KStatus CgroupFs::inode_status(FsNodeId id, DaveWireStatus* out) const {
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  uint32_t mode = inode_mode(id);
  if (mode == 0) {
    return kerr(KError::NotFound);
  }
  memset(out, 0, sizeof(*out));
  out->device = 5;
  out->inode = id;
  out->mode = mode;
  out->hard_link_count = (mode & VFS_S_IFMT) == VFS_S_IFDIR ? 2 : 1;
  int64_t now = static_cast<int64_t>(timer.realtime_ns());
  out->access_time_ns = now;
  out->modification_time_ns = now;
  out->status_change_time_ns = now;
  if ((mode & VFS_S_IFMT) == VFS_S_IFREG) {
    char tmp[k_text];
    out->size = format_cg(cg_of(id), kind_of(id), tmp, sizeof(tmp));
  }
  return kok();
}

KResult<size_t> CgroupFs::child_name(FsNodeId dir, FsNodeId child, char* out,
                                     size_t out_len) const {
  if (out == nullptr || out_len == 0) {
    return kerr_t<size_t>(KError::Inval);
  }
  Cgroup* parent = cg_of(dir);
  Cgroup* cg = cg_of_raw(child);
  if (parent == nullptr || cg == nullptr) {
    return kerr_t<size_t>(KError::NotFound);
  }
  const char* lit = nullptr;
  if (kind_of(child) == NodeKind::Dir) {
    if (cg->parent != parent && !(parent == ns_root() && cg->parent == g_root &&
                                  parent != g_root)) {
      if (cg->parent != parent) {
        return kerr_t<size_t>(KError::NotFound);
      }
    }
    lit = cg->name;
  } else if (visible(cg) == parent || cg == cg_of_raw(dir)) {
    const FileEnt* f = file_of(kind_of(child));
    lit = f != nullptr ? f->name : nullptr;
  }
  if (lit == nullptr) {
    return kerr_t<size_t>(KError::NotFound);
  }
  size_t n = strlen(lit);
  if (n >= out_len) {
    n = out_len - 1;
  }
  memcpy(out, lit, n);
  out[n] = '\0';
  return n;
}

KResult<size_t> CgroupFs::read_kernel(FsNodeId id, size_t offset, void* kbuf,
                                      size_t len) const {
  if (kbuf == nullptr) {
    return kerr_t<size_t>(KError::Inval);
  }
  char tmp[k_text];
  size_t total = format_cg(cg_of(id), kind_of(id), tmp, sizeof(tmp));
  if (offset >= total) {
    return size_t{0};
  }
  size_t avail = total - offset;
  size_t n = len < avail ? len : avail;
  memcpy(kbuf, tmp + offset, n);
  return n;
}

KResult<int64_t> CgroupFs::read(FsNodeId id, size_t offset, uintptr_t user_buf,
                                size_t len) const {
  char tmp[k_text];
  size_t total = format_cg(cg_of(id), kind_of(id), tmp, sizeof(tmp));
  if (offset >= total) {
    return int64_t{0};
  }
  size_t avail = total - offset;
  size_t n = len < avail ? len : avail;
  if (n > 0 && !UAccess::copyout(user_buf, tmp + offset, n)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return static_cast<int64_t>(n);
}

KResult<int64_t> CgroupFs::write(FsNodeId id, size_t, uintptr_t user_buf,
                                 size_t len) {
  if (len == 0) {
    return int64_t{0};
  }
  if (len > k_write_max) {
    return kerr_t<int64_t>(KError::Inval);
  }
  char tmp[k_write_max];
  if (!UAccess::copyin(tmp, user_buf, len)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  if (auto st = apply_write(id, tmp, len); !st) {
    return kerr_t<int64_t>(st.error());
  }
  return static_cast<int64_t>(len);
}

KResult<size_t> CgroupFs::write_kernel(FsNodeId id, size_t, const void* kbuf,
                                       size_t len) {
  if (len == 0) {
    return size_t{0};
  }
  if (kbuf == nullptr) {
    return kerr_t<size_t>(KError::Inval);
  }
  if (auto st = apply_write(id, static_cast<const char*>(kbuf), len); !st) {
    return kerr_t<size_t>(st.error());
  }
  return len;
}

KResult<int64_t> CgroupFs::readdir(FsNodeId dir, size_t* offset,
                                   DaveGuestDirEntry* entry) const {
  if (offset == nullptr || kind_of(dir) != NodeKind::Dir) {
    return kerr_t<int64_t>(KError::Inval);
  }
  Cgroup* cg = cg_of(dir);
  if (cg == nullptr) {
    return kerr_t<int64_t>(KError::NotFound);
  }
  size_t vis = 0;
  for (const FileEnt& f : k_files) {
    if (!file_visible(cg, f)) {
      continue;
    }
    if (vis == *offset) {
      (*offset)++;
      if (auto st = emit_dirent(entry, VFS_DT_REG, f.name); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    vis++;
  }
  size_t idx = *offset - vis;
  Cgroup* child = cg->child;
  while (child != nullptr && idx > 0) {
    child = child->sibling;
    idx--;
  }
  if (child == nullptr) {
    return int64_t{0};
  }
  (*offset)++;
  if (auto st = emit_dirent(entry, VFS_DT_DIR, child->name); !st) {
    return kerr_t<int64_t>(st.error());
  }
  return int64_t{1};
}

void CgroupFs::self_check() {
  auto fail = [](const char* msg) {
    printf("cgroup FAIL: %s\n", msg);
    for (;;) {
    }
  };
  auto vn = vfs.lookup("/sys/fs/cgroup/pids.max", nullptr, true);
  if (!vn || vn->fs() == nullptr) {
    fail("mount");
  }
  char buf[160];
  auto n = vn->fs()->read_kernel(vn->fs_id(), 0, buf, sizeof(buf) - 1);
  if (!n || *n == 0) {
    fail("pids.max empty");
  }
  buf[*n < sizeof(buf) ? *n : sizeof(buf) - 1] = '\0';
  if (strcmp(buf, "max\n") != 0) {
    fail("pids.max");
  }
  auto ctl = vfs.lookup("/sys/fs/cgroup/cgroup.controllers", nullptr, true);
  if (!ctl || !ctl->fs()) {
    fail("controllers");
  }
  n = ctl->fs()->read_kernel(ctl->fs_id(), 0, buf, sizeof(buf) - 1);
  if (!n) {
    fail("controllers read");
  }
  buf[*n < sizeof(buf) ? *n : sizeof(buf) - 1] = '\0';
  if (strstr(buf, "cpu") == nullptr || strstr(buf, "memory") == nullptr ||
      strstr(buf, "pids") == nullptr) {
    fail("controllers list");
  }
  auto root = vfs.lookup("/sys/fs/cgroup", nullptr, true);
  if (!root || !root->fs() ||
      !root->fs()->mkdir_at(root->fs_id(), "smoke")) {
    fail("mkdir");
  }
  auto sub = vfs.lookup("/sys/fs/cgroup/cgroup.subtree_control", nullptr, true);
  const char enable[] = "+cpu +cpuset +io +memory +pids\n";
  if (!sub || !sub->fs() ||
      !sub->fs()->write_kernel(sub->fs_id(), 0, enable, sizeof(enable) - 1)) {
    fail("subtree_control");
  }
  auto smoke = vfs.lookup("/sys/fs/cgroup/smoke/pids.max", nullptr, true);
  if (!smoke || !smoke->fs()) {
    fail("smoke lookup");
  }
  const char zero[] = "0\n";
  if (!smoke->fs()->write_kernel(smoke->fs_id(), 0, zero, sizeof(zero) - 1)) {
    fail("pids.max write");
  }
  Cgroup* child = child_named(g_root, "smoke");
  Cgroup* hit = nullptr;
  if (child == nullptr || room_for(child, &hit)) {
    fail("pids.max 0 still has room");
  }
  const char back[] = "max\n";
  if (!smoke->fs()->write_kernel(smoke->fs_id(), 0, back, sizeof(back) - 1)) {
    fail("pids.max restore");
  }
  auto cpu = vfs.lookup("/sys/fs/cgroup/smoke/cpu.max", nullptr, true);
  if (!cpu || !cpu->fs()) {
    fail("cpu.max lookup");
  }
  const char quota[] = "10000 100000\n";
  if (!cpu->fs()->write_kernel(cpu->fs_id(), 0, quota, sizeof(quota) - 1)) {
    fail("cpu.max write");
  }
  n = cpu->fs()->read_kernel(cpu->fs_id(), 0, buf, sizeof(buf) - 1);
  if (!n) {
    fail("cpu.max read");
  }
  buf[*n < sizeof(buf) ? *n : sizeof(buf) - 1] = '\0';
  if (strcmp(buf, "10000 100000\n") != 0) {
    printf("cgroup FAIL: cpu.max \"%s\"\n", buf);
    for (;;) {
    }
  }
  {
    IrqSave lock;
    child->remain_ticks = 1;
    child->throttled = false;
    child->next_refill = scheduler.ticks + child->period_ticks;
    consume_cg(child);
    if (!child->throttled || child->remain_ticks != 0) {
      fail("quota consume");
    }
    child->next_refill = scheduler.ticks;
    refill_cg(child);
    if (child->throttled || child->remain_ticks != 1) {
      fail("quota refill");
    }
  }
  const char unlimited[] = "max\n";
  if (!cpu->fs()->write_kernel(cpu->fs_id(), 0, unlimited,
                               sizeof(unlimited) - 1)) {
    fail("cpu.max clear");
  }
  auto mem = vfs.lookup("/sys/fs/cgroup/smoke/memory.max", nullptr, true);
  if (!mem || !mem->fs()) {
    fail("memory.max lookup");
  }
  const char memmax[] = "max\n";
  if (!mem->fs()->write_kernel(mem->fs_id(), 0, memmax, sizeof(memmax) - 1)) {
    fail("memory.max write");
  }
  auto fr = vfs.lookup("/sys/fs/cgroup/smoke/cgroup.freeze", nullptr, true);
  if (!fr || !fr->fs() ||
      !fr->fs()->write_kernel(fr->fs_id(), 0, "1\n", 2)) {
    fail("freeze");
  }
  n = fr->fs()->read_kernel(fr->fs_id(), 0, buf, sizeof(buf) - 1);
  if (!n) {
    fail("freeze read");
  }
  buf[*n < sizeof(buf) ? *n : sizeof(buf) - 1] = '\0';
  if (strcmp(buf, "1\n") != 0) {
    fail("freeze value");
  }
  auto ev = vfs.lookup("/sys/fs/cgroup/smoke/cgroup.events", nullptr, true);
  if (!ev || !ev->fs()) {
    fail("events lookup");
  }
  n = ev->fs()->read_kernel(ev->fs_id(), 0, buf, sizeof(buf) - 1);
  if (!n) {
    fail("events read");
  }
  buf[*n < sizeof(buf) ? *n : sizeof(buf) - 1] = '\0';
  if (strstr(buf, "frozen 1") == nullptr ||
      strstr(buf, "populated 0") == nullptr) {
    fail("events");
  }
  if (!fr->fs()->write_kernel(fr->fs_id(), 0, "0\n", 2)) {
    fail("thaw");
  }
  const char disable[] = "-cpu -cpuset -io -memory -pids\n";
  if (!sub->fs()->write_kernel(sub->fs_id(), 0, disable, sizeof(disable) - 1)) {
    fail("subtree disable");
  }
  if (!root->fs()->unlink_at(root->fs_id(), "smoke")) {
    fail("rmdir");
  }
  printf("cgroup ok\n");
}
