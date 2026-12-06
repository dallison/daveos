#include "cgroup.h"

#include "irqsave.h"
#include "process.h"
#include "thread.h"
#include "timer.h"
#include "uaccess.h"
#include "vfs.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Matches process.h forward declare; defined outside anon NS. */
struct Cgroup {
  bool used = false;
  bool tomb = false;
  Cgroup* parent = nullptr;
  Cgroup* child = nullptr;
  Cgroup* sibling = nullptr;
  char name[32]{};
  Process* members = nullptr;
  uint32_t nr_local = 0;
  uint32_t nr_desc = 0;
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
  uint64_t usage_ticks = 0;
  uint64_t nr_periods = 0;
  uint64_t nr_throttled = 0;
  uint64_t throttled_ticks = 0;
};

namespace {

constexpr size_t k_cap = 64;
constexpr uint32_t k_pids_unlimited = UINT32_MAX;
constexpr uint32_t k_default_period_ticks = 100; /* 1s at 100 Hz */
constexpr uint32_t k_us_per_tick = 10000;
constexpr size_t k_name_max = 32;
constexpr size_t k_text = 1024;

Cgroup g_slots[k_cap];
Cgroup* g_root = nullptr;
bool g_ready = false;

enum class NodeKind : uint8_t {
  Invalid = 0,
  Dir = 1,
  Procs = 2,
  Events = 3,
  Freeze = 4,
  PidsCurrent = 5,
  PidsMax = 6,
  PidsEvents = 7,
  CpuMax = 8,
  CpuStat = 9,
};

struct FileEnt {
  const char* name;
  NodeKind kind;
  bool writable;
};

constexpr FileEnt k_files[] = {
    {"cgroup.procs", NodeKind::Procs, true},
    {"cgroup.events", NodeKind::Events, false},
    {"cgroup.freeze", NodeKind::Freeze, true},
    {"pids.current", NodeKind::PidsCurrent, false},
    {"pids.max", NodeKind::PidsMax, true},
    {"pids.events", NodeKind::PidsEvents, false},
    {"cpu.max", NodeKind::CpuMax, true},
    {"cpu.stat", NodeKind::CpuStat, false},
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

Cgroup* cg_of(FsNodeId id) {
  uint32_t idx = id >> k_id_shift;
  if (idx == 0 || idx >= k_cap || !g_slots[idx].used) {
    return nullptr;
  }
  return &g_slots[idx];
}

const FileEnt* file_of(NodeKind kind) {
  for (const FileEnt& f : k_files) {
    if (f.kind == kind) {
      return &f;
    }
  }
  return nullptr;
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

void charge(Cgroup* c) {
  for (Cgroup* a = c; a != nullptr; a = a->parent) {
    a->nr_desc++;
  }
  if (c != nullptr) {
    c->nr_local++;
  }
}

void uncharge(Cgroup* c) {
  for (Cgroup* a = c; a != nullptr; a = a->parent) {
    if (a->nr_desc > 0) {
      a->nr_desc--;
    }
  }
  if (c != nullptr && c->nr_local > 0) {
    c->nr_local--;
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
  if (!c->cpu_limited || c->period_ticks == 0) {
    return;
  }
  if (scheduler.ticks < c->next_refill) {
    return;
  }
  if (c->throttled) {
    clear_throttle(c);
  }
  c->nr_periods++;
  c->remain_ticks = c->quota_ticks;
  c->next_refill = scheduler.ticks + c->period_ticks;
  if (c->quota_ticks == 0) {
    note_throttled(c);
  }
}

void consume_cg(Cgroup* c) {
  c->usage_ticks++;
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

bool link_member(Process* p, Cgroup* dest) {
  Cgroup* hit = nullptr;
  if (!room_for(dest, &hit)) {
    if (hit != nullptr) {
      hit->pids_events++;
    }
    return false;
  }
  charge(dest);
  p->cg_next_ = dest->members;
  dest->members = p;
  p->cg_ = dest;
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
  uncharge(c);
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

size_t format_cg(const Cgroup* c, NodeKind kind, char* buf, size_t cap) {
  if (c == nullptr || buf == nullptr || cap == 0) {
    return 0;
  }
  buf[0] = '\0';
  char line[80];
  switch (kind) {
    case NodeKind::Procs: {
      size_t used = 0;
      for (Process* p = c->members; p != nullptr; p = p->cg_next_) {
        snprintf(line, sizeof(line), "%u\n", p->id);
        used = append(buf, cap, used, line);
      }
      return used;
    }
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
    case NodeKind::Freeze:
      snprintf(buf, cap, "%u\n", c->freeze ? 1u : 0u);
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
               "usage_usec %llu\nnr_periods %llu\nnr_throttled %llu\n"
               "throttled_usec %llu\n",
               static_cast<unsigned long long>(c->usage_ticks * k_us_per_tick),
               static_cast<unsigned long long>(c->nr_periods),
               static_cast<unsigned long long>(c->nr_throttled),
               static_cast<unsigned long long>(c->throttled_ticks *
                                               k_us_per_tick));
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
      /* The source had room a moment ago; put the process back uncharged. */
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

KStatus apply_write(FsNodeId id, const char* data, size_t len) {
  Cgroup* c = cg_of(id);
  const FileEnt* f = file_of(kind_of(id));
  if (c == nullptr || f == nullptr || !f->writable || data == nullptr ||
      len > 64) {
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
      return apply_procs(c, v);
    default:
      return kerr(KError::Inval);
  }
}

KStatus emit_dirent(uintptr_t entry_uaddr, uint32_t type, const char* name) {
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
  if (!UAccess::copyout(entry_uaddr, &entry, sizeof(entry))) {
    return kerr(KError::Fault);
  }
  return kok();
}

Cgroup* alloc_slot() {
  for (size_t i = 1; i < k_cap; i++) {
    if (!g_slots[i].used && !g_slots[i].tomb) {
      Cgroup* c = &g_slots[i];
      *c = Cgroup{};
      c->used = true;
      c->pids_max = k_pids_unlimited;
      c->period_ticks = k_default_period_ticks;
      return c;
    }
  }
  return nullptr;
}

}  // namespace

namespace CgroupCtl {

void init() {
  if (g_ready) {
    return;
  }
  /* Global constructors do not run. The slot array must be zeroed here. */
  memset(g_slots, 0, sizeof(g_slots));
  g_root = alloc_slot();
  if (g_root == nullptr) {
    return;
  }
  memcpy(g_root->name, "", 1);
  g_ready = true;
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
  Cgroup* dest = (parent != nullptr && parent->cg_ != nullptr) ? parent->cg_ : g_root;
  if (child == nullptr || dest == nullptr) {
    return false;
  }
  IrqSave lock;
  return link_member(child, dest);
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
    }
  }
  charge(current);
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
  Cgroup* cg = cg_of(dir);
  if (cg == nullptr) {
    return kerr_t<FsNodeId>(KError::NotFound);
  }
  if (name == "..") {
    if (kind_of(dir) != NodeKind::Dir) {
      return make_id(NodeKind::Dir, cg);
    }
    if (cg->parent == nullptr) {
      return make_id(NodeKind::Dir, cg);
    }
    return make_id(NodeKind::Dir, cg->parent);
  }
  if (kind_of(dir) != NodeKind::Dir) {
    return kerr_t<FsNodeId>(KError::NotFound);
  }
  for (const FileEnt& f : k_files) {
    if (name == f.name) {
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
  Cgroup* c = alloc_slot();
  if (c == nullptr) {
    return kerr(KError::Nomem);
  }
  memcpy(c->name, name.data(), name.size());
  c->name[name.size()] = '\0';
  c->parent = parent;
  c->sibling = parent->child;
  parent->child = c;
  c->next_refill = scheduler.ticks + c->period_ticks;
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
  c->used = false;
  c->tomb = true;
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
  if (f == nullptr || cg_of(id) == nullptr) {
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
  Cgroup* cg = cg_of(child);
  if (parent == nullptr || cg == nullptr) {
    return kerr_t<size_t>(KError::NotFound);
  }
  const char* lit = nullptr;
  if (kind_of(child) == NodeKind::Dir) {
    if (cg->parent != parent) {
      return kerr_t<size_t>(KError::NotFound);
    }
    lit = cg->name;
  } else if (cg == parent) {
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
  if (len > 64) {
    return kerr_t<int64_t>(KError::Inval);
  }
  char tmp[64];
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
                                   uintptr_t entry_uaddr) const {
  if (offset == nullptr || kind_of(dir) != NodeKind::Dir) {
    return kerr_t<int64_t>(KError::Inval);
  }
  Cgroup* cg = cg_of(dir);
  if (cg == nullptr) {
    return kerr_t<int64_t>(KError::NotFound);
  }
  constexpr size_t nfiles = sizeof(k_files) / sizeof(k_files[0]);
  if (*offset < nfiles) {
    const FileEnt& f = k_files[(*offset)++];
    if (auto st = emit_dirent(entry_uaddr, VFS_DT_REG, f.name); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{1};
  }
  size_t idx = *offset - nfiles;
  Cgroup* child = cg->child;
  while (child != nullptr && idx > 0) {
    child = child->sibling;
    idx--;
  }
  if (child == nullptr) {
    return int64_t{0};
  }
  (*offset)++;
  if (auto st = emit_dirent(entry_uaddr, VFS_DT_DIR, child->name); !st) {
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
  char buf[128];
  auto n = vn->fs()->read_kernel(vn->fs_id(), 0, buf, sizeof(buf) - 1);
  if (!n || *n == 0) {
    fail("pids.max empty");
  }
  buf[*n < sizeof(buf) ? *n : sizeof(buf) - 1] = '\0';
  if (strcmp(buf, "max\n") != 0) {
    fail("pids.max");
  }
  auto root = vfs.lookup("/sys/fs/cgroup", nullptr, true);
  if (!root || !root->fs() ||
      !root->fs()->mkdir_at(root->fs_id(), "smoke")) {
    fail("mkdir");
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
  if (!root->fs()->unlink_at(root->fs_id(), "smoke")) {
    fail("rmdir");
  }
  printf("cgroup ok\n");
}
