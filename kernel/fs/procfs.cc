#include "procfs.h"

#include "cgroup.h"
#include "memacct.h"
#include "oom.h"

#include "cmdline.h"
#include "cpu.h"
#include "file.h"
#include "vdso.h"
#include "fs_registry.h"
#include "klog.h"
#include "kprof.h"
#include "kstat.h"
#include "perf.h"
#include "module.h"
#include "blkid.h"
#include "pci.h"
#include "pmm.h"
#include "ns.h"
#include "process.h"
#include "ptrace.h"
#if DAVEOS_CONFIG_BPF
#include "seccomp.h"
#endif
#include "thread.h"
#include "timer.h"
#include "uaccess.h"
#include "pipe.h"
#include "pmem.h"
#include "subspace/server.h"
#include "uts.h"
#include "vfs.h"
#include "sysvipc.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

namespace {

enum class NodeKind : uint8_t {
  Invalid = 0,
  Root = 1,
  Meminfo = 2,
  Cpuinfo = 3,
  Self = 4,
  PidDir = 5,
  PidStatus = 6,
  PidComm = 7,
  PidFdDir = 8,
  PidFd = 9,
  Modules = 10,
  TaskDir = 11,       /* /proc/PID/task */
  TaskTidDir = 12,    /* /proc/PID/task/TID — pid field = sched id */
  TaskTidStatus = 13, /* …/status */
  TaskTidComm = 14,   /* …/comm */
  TaskTidStat = 39,   /* …/stat — this thread's utime/stime */
  SysvipcDir = 40,    /* /proc/sysvipc */
  SysvipcShm = 41,    /* /proc/sysvipc/shm */
  SysvipcMsg = 42,    /* /proc/sysvipc/msg */
  SysvipcSem = 43,    /* /proc/sysvipc/sem */
  Kprof = 15,         /* /proc/kprof — kernel profile counters */
  Uptime = 16,        /* /proc/uptime */
  Loadavg = 17,       /* /proc/loadavg */
  Cmdline = 18,       /* /proc/cmdline */
  Version = 19,       /* /proc/version */
  Stat = 20,          /* /proc/stat */
  Mounts = 21,        /* /proc/mounts */
  Filesystems = 22,   /* /proc/filesystems */
  PidStat = 23,       /* /proc/PID/stat */
  PidCwd = 24,        /* /proc/PID/cwd symlink */
  PidExe = 25,        /* /proc/PID/exe symlink */
  PidCmdline = 26,    /* /proc/PID/cmdline */
  PidEnviron = 27,    /* /proc/PID/environ */
  PidMaps = 28,       /* /proc/PID/maps */
  SysDir = 29,        /* /proc/sys */
  SysKernelDir = 30,  /* /proc/sys/kernel */
  Sysctl = 31,        /* /proc/sys/kernel/<name>; fd field is SysctlId */
  MemAcct = 32,       /* /proc/memacct — frame and heap accounting text */
  MemMap = 33,        /* /proc/memmap — one byte per physical frame */
  PciDevices = 34,    /* /proc/pci — bus-0 functions, see Pci::format_devices */
  BlkidDevices = 35,  /* /proc/blkid — recognized superblocks, see Blkid */
  SubspaceDir = 36,   /* /proc/subspace */
  SubspaceChan = 37,  /* /proc/subspace/<name>; pid field is channel id */
  Kstat = 38,         /* /proc/kstat — kernel performance counters */
  Perf = 44,          /* /proc/perf — CPU-clock sample ring */
  PidNsDir = 45,      /* /proc/PID/ns */
  PidNsMnt = 46,
  PidNsUts = 47,
  PidNsIpc = 48,
  PidNsPid = 49,
  PidNsNet = 50,
  PidNsUser = 51,
  PidNsCgroup = 52,
  PidNsTime = 53,
  PidUidMap = 54,
  PidGidMap = 55,
  PidSetgroups = 56,
  PidTimens = 57,
  PidCgroup = 58,     /* /proc/PID/cgroup */
  SysFsDir = 59,      /* /proc/sys/fs */
  SysFsInotifyDir = 60, /* /proc/sys/fs/inotify */
  PidAuxv = 61,       /* /proc/PID/auxv */
  PidFdInfoDir = 62,
  PidFdInfo = 63,
  PidOomScore = 64,    /* /proc/PID/oom_score */
  PidOomScoreAdj = 65, /* /proc/PID/oom_score_adj */
};

struct NamedNode {
  const char* name;
  NodeKind kind;
  uint32_t dtype;
};

/* Fixed /proc entries, in readdir order. Live pids follow this table. */
constexpr NamedNode k_root_nodes[] = {
    {"meminfo", NodeKind::Meminfo, VFS_DT_REG},
    {"memacct", NodeKind::MemAcct, VFS_DT_REG},
    {"memmap", NodeKind::MemMap, VFS_DT_REG},
    {"cpuinfo", NodeKind::Cpuinfo, VFS_DT_REG},
    {"modules", NodeKind::Modules, VFS_DT_REG},
    {"pci", NodeKind::PciDevices, VFS_DT_REG},
    {"blkid", NodeKind::BlkidDevices, VFS_DT_REG},
    {"kprof", NodeKind::Kprof, VFS_DT_REG},
    {"kstat", NodeKind::Kstat, VFS_DT_REG},
    {"perf", NodeKind::Perf, VFS_DT_REG},
    {"uptime", NodeKind::Uptime, VFS_DT_REG},
    {"loadavg", NodeKind::Loadavg, VFS_DT_REG},
    {"cmdline", NodeKind::Cmdline, VFS_DT_REG},
    {"version", NodeKind::Version, VFS_DT_REG},
    {"stat", NodeKind::Stat, VFS_DT_REG},
    {"mounts", NodeKind::Mounts, VFS_DT_REG},
    {"filesystems", NodeKind::Filesystems, VFS_DT_REG},
    {"self", NodeKind::Self, VFS_DT_LNK},
    {"sys", NodeKind::SysDir, VFS_DT_DIR},
    {"sysvipc", NodeKind::SysvipcDir, VFS_DT_DIR},
    {"subspace", NodeKind::SubspaceDir, VFS_DT_DIR},
};

/* /proc/sys/kernel. The fd field of a Sysctl node is the id. */
enum class SysctlId : uint32_t {
  Ostype = 1,
  Osrelease = 2,
  Version = 3,
  Hostname = 4,
  Domainname = 5,
  PidMax = 6,
  ThreadsMax = 7,
  NrOpen = 8, /* also published as sys/fs/nr_open */
  Printk = 9, /* console mirror: 0 off, 1-8 on */
  SubspaceSlots = 10,    /* default slot count for pipe and socket channels */
  SubspaceSlotSize = 11, /* default slot size, bytes */
  Shmmax = 12,
  Shmall = 13,
  Shmmni = 14,
  Msgmni = 15,
  Msgmnb = 16,
  Msgmax = 17,
  Sem = 18,
  InotifyMaxUserWatches = 19,
  InotifyMaxUserInstances = 20,
  InotifyMaxQueuedEvents = 21,
};

struct SysctlNode {
  const char* name;
  SysctlId id;
  bool writable;
};

constexpr SysctlNode k_sys_kernel[] = {
    {"ostype", SysctlId::Ostype, false},
    {"osrelease", SysctlId::Osrelease, false},
    {"version", SysctlId::Version, false},
    {"hostname", SysctlId::Hostname, true},
    {"domainname", SysctlId::Domainname, true},
    {"pid_max", SysctlId::PidMax, true},
    {"threads-max", SysctlId::ThreadsMax, true},
    {"nr_open", SysctlId::NrOpen, true},
    {"printk", SysctlId::Printk, true},
    {"subspace_slots", SysctlId::SubspaceSlots, true},
    {"subspace_slot_size", SysctlId::SubspaceSlotSize, true},
    {"shmmax", SysctlId::Shmmax, false},
    {"shmall", SysctlId::Shmall, false},
    {"shmmni", SysctlId::Shmmni, false},
    {"msgmni", SysctlId::Msgmni, false},
    {"msgmnb", SysctlId::Msgmnb, false},
    {"msgmax", SysctlId::Msgmax, false},
    {"sem", SysctlId::Sem, false},
};

constexpr SysctlNode k_sys_inotify[] = {
    {"max_user_watches", SysctlId::InotifyMaxUserWatches, false},
    {"max_user_instances", SysctlId::InotifyMaxUserInstances, false},
    {"max_queued_events", SysctlId::InotifyMaxQueuedEvents, false},
};

const SysctlNode* sysctl_by_id(uint32_t id) {
  for (const SysctlNode& ent : k_sys_kernel) {
    if (static_cast<uint32_t>(ent.id) == id) {
      return &ent;
    }
  }
  for (const SysctlNode& ent : k_sys_inotify) {
    if (static_cast<uint32_t>(ent.id) == id) {
      return &ent;
    }
  }
  return nullptr;
}

const SysctlNode* sysctl_by_name(std::string_view name) {
  for (const SysctlNode& ent : k_sys_kernel) {
    if (name == ent.name) {
      return &ent;
    }
  }
  return nullptr;
}

const SysctlNode* inotify_sysctl_by_name(std::string_view name) {
  for (const SysctlNode& ent : k_sys_inotify) {
    if (name == ent.name) {
      return &ent;
    }
  }
  return nullptr;
}

bool sysctl_is_inotify(uint32_t id) {
  return id == static_cast<uint32_t>(SysctlId::InotifyMaxUserWatches) ||
         id == static_cast<uint32_t>(SysctlId::InotifyMaxUserInstances) ||
         id == static_cast<uint32_t>(SysctlId::InotifyMaxQueuedEvents);
}

/* /proc/PID entries. Kernel threads only see the first k_kthread_pid_ents. */
constexpr NamedNode k_pid_nodes[] = {
    {"status", NodeKind::PidStatus, VFS_DT_REG},
    {"comm", NodeKind::PidComm, VFS_DT_REG},
    {"stat", NodeKind::PidStat, VFS_DT_REG},
    {"cwd", NodeKind::PidCwd, VFS_DT_LNK},
    {"exe", NodeKind::PidExe, VFS_DT_LNK},
    {"cmdline", NodeKind::PidCmdline, VFS_DT_REG},
    {"environ", NodeKind::PidEnviron, VFS_DT_REG},
    {"maps", NodeKind::PidMaps, VFS_DT_REG},
    {"fd", NodeKind::PidFdDir, VFS_DT_DIR},
    {"fdinfo", NodeKind::PidFdInfoDir, VFS_DT_DIR},
    {"task", NodeKind::TaskDir, VFS_DT_DIR},
    {"ns", NodeKind::PidNsDir, VFS_DT_DIR},
    {"uid_map", NodeKind::PidUidMap, VFS_DT_REG},
    {"gid_map", NodeKind::PidGidMap, VFS_DT_REG},
    {"setgroups", NodeKind::PidSetgroups, VFS_DT_REG},
    {"timens_offsets", NodeKind::PidTimens, VFS_DT_REG},
    {"cgroup", NodeKind::PidCgroup, VFS_DT_REG},
    {"auxv", NodeKind::PidAuxv, VFS_DT_REG},
    {"oom_score", NodeKind::PidOomScore, VFS_DT_REG},
    {"oom_score_adj", NodeKind::PidOomScoreAdj, VFS_DT_REG},
};

constexpr NamedNode k_ns_nodes[] = {
    {"mnt", NodeKind::PidNsMnt, VFS_DT_LNK},
    {"uts", NodeKind::PidNsUts, VFS_DT_LNK},
    {"ipc", NodeKind::PidNsIpc, VFS_DT_LNK},
    {"pid", NodeKind::PidNsPid, VFS_DT_LNK},
    {"net", NodeKind::PidNsNet, VFS_DT_LNK},
    {"user", NodeKind::PidNsUser, VFS_DT_LNK},
    {"cgroup", NodeKind::PidNsCgroup, VFS_DT_LNK},
    {"time", NodeKind::PidNsTime, VFS_DT_LNK},
};
constexpr size_t k_kthread_pid_ents = 3;
/* Generated file text. Large cmdlines and maps truncate at this size. */
constexpr size_t k_proc_text = 8192;
constexpr size_t k_pid_node_count =
    sizeof(k_pid_nodes) / sizeof(k_pid_nodes[0]);

/*
 * Node id packing (FsNodeId is uint32_t):
 *   bits  0..7  kind
 *   bits  8..31 process id, virtual kernel pid, scheduler id or sysctl index
 * A descriptor number comes from the fd symlink's name, not the node id.
 */
constexpr uint32_t k_kind_mask = 0xffu;
constexpr uint32_t k_pid_shift = 8;
constexpr uint32_t k_pid_mask = 0xffffffu;

/* Virtual /proc pids for kernel threads; above Process::pid_max() / PROC_CAP. */
constexpr uint32_t k_kthread_pid_base = 0xc00000u;
static_assert(k_kthread_pid_base > PROC_CAP);
static_assert(k_kthread_pid_base + THREAD_CAP - 1 <= k_pid_mask);

constexpr FsNodeId make_id(NodeKind kind, uint32_t pid = 0) {
  return static_cast<FsNodeId>(static_cast<uint32_t>(kind) |
                               ((pid & k_pid_mask) << k_pid_shift));
}

NodeKind kind_of(FsNodeId id) {
  return static_cast<NodeKind>(id & k_kind_mask);
}

constexpr uint32_t pid_of(FsNodeId id) { return id >> k_pid_shift; }
static_assert(pid_of(make_id(NodeKind::PidDir, PROC_CAP)) == PROC_CAP);

bool parse_u32(std::string_view s, uint32_t* out) {
  if (s.empty() || out == nullptr) {
    return false;
  }
  uint32_t v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') {
      return false;
    }
    uint32_t d = static_cast<uint32_t>(c - '0');
    if (v > (0xffffffffu - d) / 10u) {
      return false;
    }
    v = v * 10u + d;
  }
  *out = v;
  return true;
}

size_t u32_to_dec(uint32_t v, char* out, size_t out_len) {
  if (out == nullptr || out_len == 0) {
    return 0;
  }
  char tmp[16];
  size_t n = 0;
  do {
    tmp[n++] = static_cast<char>('0' + (v % 10u));
    v /= 10u;
  } while (v != 0 && n < sizeof(tmp));
  if (n >= out_len) {
    n = out_len - 1;
  }
  for (size_t i = 0; i < n; i++) {
    out[i] = tmp[n - 1 - i];
  }
  out[n] = '\0';
  return n;
}

KStatus rofs() { return kerr(KError::Inval); }

char state_char(ProcState st) {
  switch (st) {
    case PROC_LIVE:
      return 'R';
    case PROC_ZOMBIE:
      return 'Z';
    case PROC_STOPPED:
      return 'T';
    default:
      return '?';
  }
}

char thread_state_char(uint8_t st) {
  switch (st) {
    case THREAD_READY:
    case THREAD_RUNNING:
      return 'R';
    case THREAD_SLEEPING:
    case THREAD_WAITING:
      return 'S';
    case THREAD_DEAD:
      return 'Z';
    default:
      return '?';
  }
}

[[nodiscard]] bool is_kthread_pid(uint32_t pid) {
  return pid >= k_kthread_pid_base &&
         pid < k_kthread_pid_base + static_cast<uint32_t>(THREAD_CAP);
}

[[nodiscard]] uint32_t kthread_virtual_pid(uint32_t tid) {
  return k_kthread_pid_base + tid;
}

[[nodiscard]] Thread* find_kthread(uint32_t pid) {
  if (!is_kthread_pid(pid) || (Ns::current_pid() && Ns::current_pid()->level())) {
    return nullptr;
  }
  uint32_t tid = pid - k_kthread_pid_base;
  Thread* t = scheduler.thread_slot(tid);
  if (!scheduler.is_kernel_thread(t)) {
    return nullptr;
  }
  return t;
}

[[nodiscard]] bool pid_dir_exists(uint32_t pid) {
  return Ns::visible_in_current_pidns(Process::find(pid)) ||
         find_kthread(pid) != nullptr;
}

[[nodiscard]] bool is_ns_kind(NodeKind k) {
  return k >= NodeKind::PidNsMnt && k <= NodeKind::PidNsTime;
}

[[nodiscard]] NsType ns_type_of_kind(NodeKind k) {
  return static_cast<NsType>(static_cast<uint8_t>(k) -
                             static_cast<uint8_t>(NodeKind::PidNsMnt));
}

[[nodiscard]] Process* proc_from_visible_name(uint32_t vis) {
  return Ns::find_visible(vis);
}

/* User thread by scheduler slot id (stored in TaskTid* node ids). */
[[nodiscard]] Thread* find_user_thread_sched(uint32_t sched_id) {
  if (sched_id >= THREAD_CAP) {
    return nullptr;
  }
  Thread* t = scheduler.thread_slot(sched_id);
  if (t == nullptr || t->state == THREAD_UNUSED ||
      !Ns::visible_in_current_pidns(t->proc)) {
    return nullptr;
  }
  return t;
}

uint32_t visible_tid(Thread* t) {
  return (t->uflags & THREAD_UF_MAIN) ? Ns::visible_pid(t->proc) : t->tid;
}

[[nodiscard]] Thread* find_live_proc_thread(Process* p, uint32_t local_tid) {
  if (p == nullptr || local_tid == 0) {
    return nullptr;
  }
  for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
    if (visible_tid(t) == local_tid && t->state != THREAD_UNUSED) {
      return t;
    }
  }
  return nullptr;
}

/* Stream one record at a time so even a 32-CPU listing fits the kernel
 * stack. A null destination measures the entire file for stat. */
size_t read_cpuinfo(size_t offset, char* buf, size_t buflen) {
  size_t used = 0;
  uint32_t ncpu = g_cpu_count == 0 ? 1u : g_cpu_count;
  for (uint32_t i = 0; i < ncpu; i++) {
    char record[1024];
    int n = snprintf(record, sizeof(record), "processor\t: %u\n", i);
    if (n < 0 || static_cast<size_t>(n) >= sizeof(record)) {
      break;
    }
    size_t len = static_cast<size_t>(n);
    len += cpu_info_fields(i, record + len, sizeof(record) - len);
    if (buf == nullptr) {
      used += len;
      continue;
    }
    if (offset >= len) {
      offset -= len;
      continue;
    }
    size_t take = len - offset;
    if (take > buflen - used) {
      take = buflen - used;
    }
    memcpy(buf + used, record + offset, take);
    used += take;
    offset = 0;
    if (used == buflen) {
      break;
    }
  }
  return used;
}

/* Linux-ish /proc/modules: name size refs Live/Builtin [address] */
size_t format_modules(char* buf, size_t buflen) {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  size_t used = 0;
  for (Module* m = ModuleTable::list_head(); m != nullptr; m = m->next) {
    if (m->name == nullptr) {
      continue;
    }
    char line[128];
    int n = snprintf(line, sizeof(line), "%s %zu %u %s 0x%llx\n", m->name,
                     m->size, m->refs, m->builtin ? "Builtin" : "Live",
                     static_cast<unsigned long long>(
                         reinterpret_cast<uintptr_t>(m->base)));
    if (n < 0) {
      continue;
    }
    size_t ln = static_cast<size_t>(n);
    if (ln >= sizeof(line)) {
      ln = sizeof(line) - 1;
    }
    if (used + ln + 1 >= buflen) {
      break;
    }
    memcpy(buf + used, line, ln);
    used += ln;
  }
  buf[used] = '\0';
  return used;
}

size_t append_sandbox_status(const Thread* t, char* buf, size_t buflen, size_t used) {
  if (!t || !t->proc || used >= buflen) return used;
  const Process* p = t->proc;
  if (t->uflags & THREAD_UF_MAIN) {
    // PID links run from the innermost namespace to the initial namespace.
    // Report only the suffix visible to this reader, in Linux display order.
    auto links = p->pid_links();
    size_t i = 0;
    while (i < links.size() && links[i].ns != Ns::current_pid()) ++i;
    if (i < links.size()) {
      for (size_t j = i + 1; j > 0; --j) {
        int n = snprintf(buf + used, buflen - used, "%s\t%u%s",
                         j == i + 1 ? "NSpid:" : "", links[j - 1].pid,
                         j == 1 ? "\n" : "");
        if (n < 0) return used;
        if (static_cast<size_t>(n) >= buflen - used) return buflen - 1;
        used += static_cast<size_t>(n);
      }
    }
  }
  unsigned filters = 0;
#if DAVEOS_CONFIG_BPF
  filters = Seccomp::depth(*t);
#endif
  int n = snprintf(buf + used, buflen - used,
                   "CapInh:\t%016llx\nCapPrm:\t%016llx\nCapEff:\t%016llx\nCapAmb:\t%016llx\n"
                   "NoNewPrivs:\t%u\nSeccomp:\t%u\nSeccomp_filters:\t%u\n",
                   static_cast<unsigned long long>(p->cap_inh_),
                   static_cast<unsigned long long>(p->cap_perm_),
                   static_cast<unsigned long long>(p->cap_eff_),
                   static_cast<unsigned long long>(p->cap_amb_),
                   t->no_new_privs ? 1u : 0u, filters ? 2u : 0u, filters);
  if (n < 0) return used;
  used += static_cast<size_t>(n);
  return used < buflen ? used : buflen - 1;
}

size_t format_status(Process* p, char* buf, size_t buflen) {
  if (p == nullptr) {
    return 0;
  }
  uint32_t vis = Ns::visible_pid(p);
  Process* reader = Process::current;
  uint32_t ppid = Ns::visible_pid(p->parent);
  AddrSpace::Census cen{};
  p->as.census(&cen);
  unsigned long long rss_kb =
      static_cast<unsigned long long>(cen.local_pages + cen.shared_pages) *
      (PAGE_SIZE / 1024u);
  int n = snprintf(buf, buflen,
                   "Name:\t%s\n"
                   "State:\t%c\n"
                   "Tgid:\t%u\n"
                   "Pid:\t%u\n"
                   "PPid:\t%u\n"
                   "TracerPid:\t%u\n"
                   "Uid:\t%u\t%u\t%u\t%u\n"
                   "Gid:\t%u\t%u\t%u\t%u\n"
                   "Threads:\t%u\n"
                   "VmLck:\t%llu kB\n"
                   "VmRSS:\t%llu kB\n"
                   "Groups:\t",
                   p->name[0] != '\0' ? p->name : "?",
                   p->thread && p->thread->ptrace_frozen ? 't' : state_char(p->state),
                   vis, vis, ppid, Ptrace::tracer_pid(p->thread), Ns::map_uid_out(reader, p->uid()),
                   Ns::map_uid_out(reader, p->euid()), Ns::map_uid_out(reader, p->suid()),
                   Ns::map_uid_out(reader, p->euid()), Ns::map_gid_out(reader, p->gid()),
                   Ns::map_gid_out(reader, p->egid()), Ns::map_gid_out(reader, p->sgid()),
                   Ns::map_gid_out(reader, p->egid()),
                   p->live_threads,
                   static_cast<unsigned long long>(p->mm_ ? p->mm_->locked / 1024u : 0),
                   rss_kb);
  if (n < 0) {
    return 0;
  }
  size_t used = static_cast<size_t>(n);
  if (used >= buflen) {
    return buflen > 0 ? buflen - 1 : 0;
  }
  for (uint32_t i = 0; i < p->ngroups_ && used + 1 < buflen; i++) {
    int g = snprintf(buf + used, buflen - used, "%u ",
                     Ns::map_gid_out(reader, p->groups_[i]));
    if (g < 0) {
      break;
    }
    if (used + static_cast<size_t>(g) >= buflen) {
      return buflen - 1;
    }
    used += static_cast<size_t>(g);
  }
  if (used + 1 < buflen) {
    buf[used++] = '\n';
    buf[used] = '\0';
  }
  return append_sandbox_status(p->thread, buf, buflen, used);
}

size_t format_kthread_status(Thread* t, char* buf, size_t buflen) {
  if (t == nullptr) {
    return 0;
  }
  uint32_t pid = kthread_virtual_pid(t->id);
  const char* raw = t->name != nullptr && t->name[0] != '\0' ? t->name : "?";
  char name[48];
  int nn = snprintf(name, sizeof(name), "[%s]", raw);
  if (nn < 0) {
    name[0] = '[';
    name[1] = '?';
    name[2] = ']';
    name[3] = '\0';
  }
  int n = snprintf(buf, buflen,
                   "Name:\t%s\n"
                   "State:\t%c\n"
                   "Tgid:\t%u\n"
                   "Pid:\t%u\n"
                   "PPid:\t0\n"
                   "Uid:\t0\t0\t0\t0\n"
                   "Gid:\t0\t0\t0\t0\n"
                   "Threads:\t1\n"
                   "CPU:\t%u\n",
                   name, thread_state_char(t->state), pid, pid,
                   static_cast<unsigned>(t->last_cpu));
  if (n < 0) {
    return 0;
  }
  if (static_cast<size_t>(n) >= buflen) {
    return buflen > 0 ? buflen - 1 : 0;
  }
  return static_cast<size_t>(n);
}

size_t format_comm(Process* p, char* buf, size_t buflen) {
  if (p == nullptr || buflen == 0) {
    return 0;
  }
  const char* name = p->name[0] != '\0' ? p->name : "?";
  size_t n = strlen(name);
  if (n + 1 >= buflen) {
    n = buflen - 1;
  }
  if (n > 0) {
    memcpy(buf, name, n);
  }
  if (n + 1 < buflen) {
    buf[n++] = '\n';
  }
  buf[n] = '\0';
  return n;
}

size_t format_kthread_comm(Thread* t, char* buf, size_t buflen) {
  if (t == nullptr || buflen == 0) {
    return 0;
  }
  const char* raw = t->name != nullptr && t->name[0] != '\0' ? t->name : "?";
  int n = snprintf(buf, buflen, "[%s]\n", raw);
  if (n < 0) {
    return 0;
  }
  if (static_cast<size_t>(n) >= buflen) {
    return buflen > 0 ? buflen - 1 : 0;
  }
  return static_cast<size_t>(n);
}

/* /proc/PID/task/TID/status — Pid is the visible tid; Tgid is the process. */
size_t format_task_status(Thread* t, char* buf, size_t buflen) {
  if (t == nullptr || t->proc == nullptr) {
    return 0;
  }
  Process* p = t->proc;
  uint32_t ppid = Ns::visible_pid(p->parent);
  Process* reader = Process::current;
  const char* name = p->name[0] != '\0' ? p->name : "?";
  int n = snprintf(buf, buflen,
                   "Name:\t%s\n"
                   "State:\t%c\n"
                   "Tgid:\t%u\n"
                   "Pid:\t%u\n"
                   "PPid:\t%u\n"
                   "TracerPid:\t%u\n"
                   "Uid:\t%u\t%u\t%u\t%u\n"
                   "Gid:\t%u\t%u\t%u\t%u\n"
                   "Groups:\t\n"
                   "Threads:\t1\n"
                   "CPU:\t%u\n",
                   name, t->ptrace_frozen ? 't' : thread_state_char(t->state),
                   Ns::visible_pid(p), visible_tid(t), ppid, Ptrace::tracer_pid(t),
                   Ns::map_uid_out(reader, p->uid()), Ns::map_uid_out(reader, p->euid()),
                   Ns::map_uid_out(reader, p->suid()), Ns::map_uid_out(reader, p->euid()),
                   Ns::map_gid_out(reader, p->gid()), Ns::map_gid_out(reader, p->egid()),
                   Ns::map_gid_out(reader, p->sgid()), Ns::map_gid_out(reader, p->egid()),
                   static_cast<unsigned>(t->last_cpu));
  if (n < 0) {
    return 0;
  }
  if (static_cast<size_t>(n) >= buflen) {
    return buflen > 0 ? buflen - 1 : 0;
  }
  return append_sandbox_status(t, buf, buflen, static_cast<size_t>(n));
}

size_t format_task_comm(Thread* t, char* buf, size_t buflen) {
  if (t == nullptr || t->proc == nullptr || buflen == 0) {
    return 0;
  }
  const char* name = t->proc->name[0] != '\0' ? t->proc->name : "?";
  size_t n = strlen(name);
  if (n + 1 >= buflen) {
    n = buflen - 1;
  }
  if (n > 0) {
    memcpy(buf, name, n);
  }
  if (n + 1 < buflen) {
    buf[n++] = '\n';
  }
  buf[n] = '\0';
  return n;
}

size_t format_self_target(char* buf, size_t buflen) {
  Process* cur = Process::current;
  if (cur == nullptr) {
    return 0;
  }
  return u32_to_dec(Ns::visible_pid(cur), buf, buflen);
}

bool parse_open_fd(Process* p, std::string_view name, uint32_t* fd) {
  return p != nullptr && parse_u32(name, fd) && *fd < p->fds.nofile() &&
         p->fds.file(static_cast<int>(*fd)) != nullptr;
}

size_t format_fd_target(Process* p, int fd, char* buf, size_t buflen) {
  if (p == nullptr || buf == nullptr || buflen == 0) {
    return 0;
  }
  File* f = p->fds.file(fd);
  if (f == nullptr) {
    return 0;
  }
  if (Vnode* vn = f->vnode()) {
    if (vn->is_secret()) {
      const char* s = "anon_inode:[secretmem]";
      size_t n = strlen(s);
      if (n >= buflen) {
        n = buflen - 1;
      }
      memcpy(buf, s, n);
      buf[n] = '\0';
      return n;
    }
    if (vn->is_memfd()) {
      int n = snprintf(buf, buflen, "memfd:%.*s (deleted)",
                       static_cast<int>(vn->name().size()), vn->name().data());
      if (n < 0 || buflen == 0) {
        return 0;
      }
      if (static_cast<size_t>(n) >= buflen) {
        return buflen - 1;
      }
      return static_cast<size_t>(n);
    }
    if (vn->kind() == VnodeKind::Console) {
      const char* s = "/dev/console";
      size_t n = strlen(s);
      if (n >= buflen) {
        n = buflen - 1;
      }
      memcpy(buf, s, n);
      buf[n] = '\0';
      return n;
    }
    if (vfs.format_path(vn, buf, buflen)) {
      return strlen(buf);
    }
    const char* s = "anon_inode:[file]";
    size_t n = strlen(s);
    if (n >= buflen) {
      n = buflen - 1;
    }
    memcpy(buf, s, n);
    buf[n] = '\0';
    return n;
  }
  if (PmemBuf* dmabuf = f->pmem(); dmabuf != nullptr && dmabuf->is_dmabuf()) {
    const char* s = "anon_inode:[dmabuf]";
    size_t n = strlen(s);
    if (n >= buflen) {
      n = buflen - 1;
    }
    memcpy(buf, s, n);
    buf[n] = '\0';
    return n;
  }
  if (f->pipe() != nullptr) {
    int n = snprintf(buf, buflen, "pipe:[%llx]",
                     static_cast<unsigned long long>(
                         reinterpret_cast<uintptr_t>(f->pipe())));
    return n > 0 ? static_cast<size_t>(n) : 0;
  }
  if (f->unix_sock() != nullptr) {
    int n = snprintf(buf, buflen, "socket:[%llx]",
                     static_cast<unsigned long long>(
                         reinterpret_cast<uintptr_t>(f->unix_sock())));
    return n > 0 ? static_cast<size_t>(n) : 0;
  }
  if (f->device() != nullptr && f->device()->as_eventfd() != nullptr) {
    const char* s = "anon_inode:[eventfd]";
    size_t n = strlen(s);
    if (n >= buflen) {
      n = buflen - 1;
    }
    memcpy(buf, s, n);
    buf[n] = '\0';
    return n;
  }
  if (f->inotify() != nullptr) {
    const char* s = "anon_inode:[inotify]";
    size_t n = strlen(s);
    if (n >= buflen) {
      n = buflen - 1;
    }
    memcpy(buf, s, n);
    buf[n] = '\0';
    return n;
  }
  if (f->timerfd() != nullptr) {
    const char* s = "anon_inode:[timerfd]";
    size_t n = strlen(s);
    if (n >= buflen) {
      n = buflen - 1;
    }
    memcpy(buf, s, n);
    buf[n] = '\0';
    return n;
  }
  if (f->epoll() != nullptr) {
    const char* s = "anon_inode:[eventpoll]";
    size_t n = strlen(s);
    if (n >= buflen) {
      n = buflen - 1;
    }
    memcpy(buf, s, n);
    buf[n] = '\0';
    return n;
  }
  if (f->device() != nullptr) {
    const char* s = "anon_inode:[device]";
    size_t n = strlen(s);
    if (n >= buflen) {
      n = buflen - 1;
    }
    memcpy(buf, s, n);
    buf[n] = '\0';
    return n;
  }
  return 0;
}

struct ProcCounts {
  uint32_t running = 0;
  uint32_t blocked = 0;
  uint32_t threads = 0;
};

ProcCounts proc_counts() {
  ProcCounts c;
  for (size_t tid = 0; tid < scheduler.slot_count(); tid++) {
    Thread* t = scheduler.thread_slot(tid);
    if (t == nullptr || t->state == THREAD_UNUSED || t->state == THREAD_DEAD) {
      continue;
    }
    c.threads++;
    if (t->state == THREAD_READY || t->state == THREAD_RUNNING) {
      c.running++;
    } else if (t->state == THREAD_SLEEPING || t->state == THREAD_WAITING) {
      c.blocked++;
    }
  }
  return c;
}

size_t format_fixed(char* buf, size_t buflen, int n) {
  if (n < 0) {
    return 0;
  }
  if (static_cast<size_t>(n) >= buflen) {
    return buflen > 0 ? buflen - 1 : 0;
  }
  return static_cast<size_t>(n);
}

/* 11-bit fixed-point load (Linux FSHIFT) as d.dd. */
void load_parts(uint64_t load, unsigned long long* ip, unsigned long long* frac) {
  *ip = static_cast<unsigned long long>(load >> 11);
  *frac = static_cast<unsigned long long>(((load & 2047u) * 100u) >> 11);
}

/* /proc/uptime: seconds.centiseconds of uptime, then idle. */
size_t format_uptime(char* buf, size_t buflen) {
  CpuTimes ct{};
  scheduler.read_cpu(&ct);
  uint64_t ns = timer.monotonic_ns();
  uint64_t sec = ns / 1000000000ull;
  uint64_t csec = (ns / 10000000ull) % 100ull;
  uint64_t isec = ct.idle / 100ull;
  uint64_t icsec = ct.idle % 100ull;
  int n = snprintf(buf, buflen, "%llu.%02llu %llu.%02llu\n",
                   static_cast<unsigned long long>(sec),
                   static_cast<unsigned long long>(csec),
                   static_cast<unsigned long long>(isec),
                   static_cast<unsigned long long>(icsec));
  return format_fixed(buf, buflen, n);
}

/*
 * /proc/loadavg. 1/5/15 are the Linux 5-second exponential decay of
 * runnable threads. The fourth field is the live runnable/total count.
 */
size_t format_loadavg(char* buf, size_t buflen) {
  ProcCounts c = proc_counts();
  CpuTimes ct{};
  scheduler.read_cpu(&ct);
  unsigned long long a = 0, af = 0, b = 0, bf = 0, d = 0, df = 0;
  load_parts(ct.load_1, &a, &af);
  load_parts(ct.load_5, &b, &bf);
  load_parts(ct.load_15, &d, &df);
  int n = snprintf(buf, buflen, "%llu.%02llu %llu.%02llu %llu.%02llu %u/%u %u\n",
                   a, af, b, bf, d, df, c.running, c.threads,
                   Process::last_pid());
  return format_fixed(buf, buflen, n);
}

size_t format_cmdline(char* buf, size_t buflen) {
  const char* raw = Cmdline::raw();
  if (raw == nullptr) {
    raw = "";
  }
  int n = snprintf(buf, buflen, "%s\n", raw);
  return format_fixed(buf, buflen, n);
}

size_t format_version(char* buf, size_t buflen) {
  int n = snprintf(buf, buflen, "DaveOS version %s %s (daveos) (%s)\n",
                   Uts::release(), Uts::version(), cpu_arch_name());
  return format_fixed(buf, buflen, n);
}

/*
 * /proc/stat. Ticks are 100 Hz. user is EL0, system is EL1 (kernel threads
 * and syscalls), idle is the idle thread. nice/iowait/irq/guest stay 0.
 */
size_t format_stat(char* buf, size_t buflen) {
  ProcCounts c = proc_counts();
  CpuTimes ct{};
  scheduler.read_cpu(&ct);
  uint64_t mono = timer.monotonic_ns();
  uint64_t real = timer.realtime_ns();
  uint64_t btime = real >= mono ? (real - mono) / 1000000000ull : 0;
  int n = snprintf(
      buf, buflen,
      "cpu  %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
      static_cast<unsigned long long>(ct.user),
      static_cast<unsigned long long>(ct.nice),
      static_cast<unsigned long long>(ct.system),
      static_cast<unsigned long long>(ct.idle),
      static_cast<unsigned long long>(ct.iowait),
      static_cast<unsigned long long>(ct.irq),
      static_cast<unsigned long long>(ct.softirq),
      static_cast<unsigned long long>(ct.steal),
      static_cast<unsigned long long>(ct.guest),
      static_cast<unsigned long long>(ct.guest_nice));
  if (n < 0) {
    return 0;
  }
  size_t used = static_cast<size_t>(n);
  if (used >= buflen) {
    return buflen > 0 ? buflen - 1 : 0;
  }
  uint32_t ncpu = g_cpu_count == 0 ? 1u : g_cpu_count;
  for (uint32_t i = 0; i < ncpu && used + 1 < buflen; i++) {
    CpuTimes one{};
    scheduler.read_cpu_n(i, &one);
    int ln = snprintf(
        buf + used, buflen - used,
        "cpu%u %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n", i,
        static_cast<unsigned long long>(one.user),
        static_cast<unsigned long long>(one.nice),
        static_cast<unsigned long long>(one.system),
        static_cast<unsigned long long>(one.idle),
        static_cast<unsigned long long>(one.iowait),
        static_cast<unsigned long long>(one.irq),
        static_cast<unsigned long long>(one.softirq),
        static_cast<unsigned long long>(one.steal),
        static_cast<unsigned long long>(one.guest),
        static_cast<unsigned long long>(one.guest_nice));
    if (ln < 0 || static_cast<size_t>(ln) >= buflen - used) {
      break;
    }
    used += static_cast<size_t>(ln);
  }
  int tail = snprintf(buf + used, buflen - used,
                      "ctxt %llu\n"
                      "btime %llu\n"
                      "processes %u\n"
                      "procs_running %u\n"
                      "procs_blocked %u\n",
                      static_cast<unsigned long long>(ct.ctxt),
                      static_cast<unsigned long long>(btime),
                      Process::procs_created(), c.running, c.blocked);
  if (tail > 0 && static_cast<size_t>(tail) < buflen - used) {
    used += static_cast<size_t>(tail);
  }
  return used;
}

size_t format_filesystems(char* buf, size_t buflen) {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  size_t used = 0;
  buf[0] = '\0';
  for (FsTypeEntry* e = FsRegistry::head(); e != nullptr; e = e->next) {
    if (e->name == nullptr) {
      continue;
    }
    bool blockfs =
        strcmp(e->name, "davefs") == 0 || strcmp(e->name, "ext4") == 0 ||
        strcmp(e->name, "squashfs") == 0;
    char line[64];
    int n = snprintf(line, sizeof(line), "%s%s\n", blockfs ? "" : "nodev\t",
                     e->name);
    if (n < 0) {
      continue;
    }
    size_t ln = static_cast<size_t>(n);
    if (ln >= sizeof(line)) {
      ln = sizeof(line) - 1;
    }
    if (used + ln + 1 >= buflen) {
      break;
    }
    memcpy(buf + used, line, ln);
    used += ln;
  }
  buf[used] = '\0';
  return used;
}

/* stat(5) comm token: no parentheses or whitespace. */
void copy_stat_comm(char* dst, size_t dst_len, const char* src) {
  if (dst == nullptr || dst_len == 0) {
    return;
  }
  size_t n = 0;
  if (src != nullptr) {
    for (; src[n] != '\0' && n + 1 < dst_len; n++) {
      char c = src[n];
      if (c == '(' || c == ')' || c == ' ' || c == '\n' || c == '\t') {
        c = '_';
      }
      dst[n] = c;
    }
  }
  if (n == 0) {
    dst[0] = '?';
    n = 1;
  }
  dst[n] = '\0';
}

size_t format_pid_stat(Process* p, char* buf, size_t buflen) {
  if (p == nullptr) {
    return 0;
  }
  char comm[16];
  copy_stat_comm(comm, sizeof(comm), p->name[0] != '\0' ? p->name : "?");
  uint32_t ppid = Ns::visible_pid(p->parent);
  /* Linux convention: priority is 20 + nice; nice is the process's nice. */
  int pri = 20 + p->nice();
  uint32_t tpgid = p->ctty_rdev_ != 0 ? Process::tty_fg_pgid() : 0;
  uint64_t ut = 0;
  uint64_t st = 0;
  for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
    ut += t->uticks;
    st += t->sticks;
  }
  int n = snprintf(buf, buflen,
                   "%u (%s) %c %u %u %u %u %u "
                   "0 0 0 0 0 %llu %llu 0 0 "
                   "%d %d %u 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
                   Ns::visible_pid(p), comm, state_char(p->state), ppid,
                   Ns::visible_group(p->pgid_), Ns::visible_group(p->sid_),
                   p->ctty_rdev_, Ns::visible_group(tpgid), static_cast<unsigned long long>(ut),
                   static_cast<unsigned long long>(st), pri, p->nice(),
                   p->live_threads);
  return format_fixed(buf, buflen, n);
}

size_t format_task_stat(Thread* t, char* buf, size_t buflen) {
  if (t == nullptr || t->proc == nullptr) {
    return 0;
  }
  Process* p = t->proc;
  char comm[16];
  copy_stat_comm(comm, sizeof(comm), p->name[0] != '\0' ? p->name : "?");
  uint32_t ppid = Ns::visible_pid(p->parent);
  int pri = 20 + t->sched_nice;
  uint32_t tpgid = p->ctty_rdev_ != 0 ? Process::tty_fg_pgid() : 0;
  int n = snprintf(buf, buflen,
                   "%u (%s) %c %u %u %u %u %u "
                   "0 0 0 0 0 %llu %llu 0 0 "
                   "%d %d 1 0 0 0 0 0 0 0 0 0 0 0 0 0 "
                   "%u\n",
                   visible_tid(t), comm, t->ptrace_frozen ? 't' : thread_state_char(t->state), ppid,
                   Ns::visible_group(p->pgid_), Ns::visible_group(p->sid_),
                   p->ctty_rdev_, Ns::visible_group(tpgid),
                   static_cast<unsigned long long>(t->uticks),
                   static_cast<unsigned long long>(t->sticks), pri, t->sched_nice,
                   static_cast<unsigned>(t->last_cpu));
  return format_fixed(buf, buflen, n);
}

size_t format_kthread_stat(Thread* t, char* buf, size_t buflen) {
  if (t == nullptr) {
    return 0;
  }
  const char* raw = t->name != nullptr && t->name[0] != '\0' ? t->name : "?";
  char labeled[48];
  int nn = snprintf(labeled, sizeof(labeled), "[%s]", raw);
  if (nn < 0) {
    labeled[0] = '?';
    labeled[1] = '\0';
  }
  char comm[48];
  copy_stat_comm(comm, sizeof(comm), labeled);
  int n = snprintf(buf, buflen,
                   "%u (%s) %c 0 0 0 0 0 "
                   "0 0 0 0 0 0 %llu 0 0 "
                   "%u 0 1 0 0 0 0 0 0 0 0 0 0 0 0 0 "
                   "%u\n",
                   kthread_virtual_pid(t->id), comm, thread_state_char(t->state),
                   static_cast<unsigned long long>(t->sticks),
                   static_cast<unsigned>(t->base_priority),
                   static_cast<unsigned>(t->last_cpu));
  return format_fixed(buf, buflen, n);
}

bool pid_entry_visible(uint32_t pid, NodeKind kind) {
  Process* p = Process::find(pid);
  if (kind == NodeKind::PidCwd) {
    return p != nullptr && p->fds.cwd() != nullptr;
  }
  if (kind == NodeKind::PidExe) {
    return p != nullptr && !p->exe_path_.empty();
  }
  return true;
}

size_t format_blob(const std::string& s, char* buf, size_t buflen) {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  size_t n = s.size();
  if (n >= buflen) {
    n = buflen - 1;
  }
  if (n > 0) {
    memcpy(buf, s.data(), n);
  }
  buf[n] = '\0';
  return n;
}

size_t format_exe(Process* p, char* buf, size_t buflen) {
  if (p == nullptr) {
    return 0;
  }
  return format_blob(p->exe_path_, buf, buflen);
}

void map_perms(unsigned prot, bool shared, char out[5]) {
  out[0] = '-';
  out[1] = '-';
  out[2] = '-';
  out[3] = shared ? 's' : 'p';
  out[4] = '\0';
  if (prot == VMM_PAGE_RX_EL0) {
    out[0] = 'r';
    out[2] = 'x';
  } else if (prot == VMM_PAGE_RWX_EL0) {
    out[0] = 'r';
    out[1] = 'w';
    out[2] = 'x';
  } else if (prot == VMM_PAGE_RW_EL0) {
    out[0] = 'r';
    out[1] = 'w';
  } else if (prot == VMM_PAGE_R_EL0) {
    out[0] = 'r';
  }
}

struct MapsSink {
  size_t skip = 0;
  char* buf = nullptr;
  size_t cap = 0;
  size_t got = 0;
  size_t total = 0;
  const Process* proc = nullptr;
};

bool append_map_line(MapsSink* m, uintptr_t start, uintptr_t end, unsigned prot,
                     bool shared, const char* label) {
  char perms[5];
  map_perms(prot, shared, perms);
  char line[384];
  int n;
  if (label != nullptr && label[0] != '\0') {
    n = snprintf(line, sizeof(line), "%016llx-%016llx %s 00000000 00:00 0 %s\n",
                 static_cast<unsigned long long>(start),
                 static_cast<unsigned long long>(end), perms, label);
  } else {
    /* Linux maps always has a space after the inode, even with no pathname.
     * crashpad GetDelim(' ') on the inode field requires that space. */
    n = snprintf(line, sizeof(line), "%016llx-%016llx %s 00000000 00:00 0 \n",
                 static_cast<unsigned long long>(start),
                 static_cast<unsigned long long>(end), perms);
  }
  if (n < 0) {
    return false;
  }
  size_t ln = static_cast<size_t>(n);
  if (ln >= sizeof(line)) {
    ln = sizeof(line) - 1;
  }
  size_t line_off = m->total;
  m->total += ln;
  if (m->buf == nullptr || m->cap == 0 || m->got == m->cap) {
    return true;
  }
  size_t line_end = line_off + ln;
  size_t want_end = m->skip + m->cap;
  if (line_end <= m->skip || line_off >= want_end) {
    return true;
  }
  size_t from = line_off < m->skip ? m->skip - line_off : 0;
  size_t to = line_end > want_end ? ln - (line_end - want_end) : ln;
  size_t take = to - from;
  memcpy(m->buf + m->got, line + from, take);
  m->got += take;
  return m->got < m->cap;
}

bool on_mapped_range(const VmMappedRange& range, void* arg) {
  auto* m = static_cast<MapsSink*>(arg);
  // Only label boundaries can split a VMA. Walking every page of a sparse
  // V8 reservation stalls all other syscalls behind the kernel lock.
  const Process* p = m->proc;
  struct Label {
    uintptr_t start, end;
    const char* text;
  };
  const Label labels[] = {
      {USER_VA_MIN, USER_ELF_END, p->exe_path_.c_str()},
      {USER_VVAR_BASE, USER_VVAR_BASE + PAGE_SIZE, "[vvar]"},
      {USER_VDSO_BASE, USER_VDSO_BASE + 8u * PAGE_SIZE, "[vdso]"},
      {USER_HEAP_BASE, (p->mm_->brk_cur + PAGE_SIZE - 1) & ~(uintptr_t(PAGE_SIZE) - 1), "[heap]"},
      {USER_STACK_LIMIT, USER_STACK_TOP, "[stack]"},
  };
  uintptr_t a = range.start;
  for (const auto& label : labels) {
    if (a >= range.end) return true;
    if (label.start >= range.end) break;
    if (label.end <= a || label.end <= label.start || !label.text[0]) continue;
    if (a < label.start) {
      if (!append_map_line(m, a, label.start, range.prot, range.shared, "")) return false;
      a = label.start;
    }
    uintptr_t b = label.end < range.end ? label.end : range.end;
    if (!append_map_line(m, a, b, range.prot, range.shared, label.text)) return false;
    a = b;
  }
  return a == range.end || append_map_line(m, a, range.end, range.prot, range.shared, "");
}

size_t maps_read(const Process* p, size_t offset, char* buf, size_t buflen) {
  if (p == nullptr || p->as.root == nullptr) {
    return 0;
  }
  MapsSink m{};
  m.skip = offset;
  m.buf = buf;
  m.cap = buflen;
  m.proc = p;
  p->as.for_each_vma(on_mapped_range, &m);
  if (buf == nullptr) {
    return m.total;
  }
  return m.got;
}

/* VMAs, including reserved pages that have no PTE yet. */
size_t format_maps(const Process* p, char* buf, size_t buflen) {
  if (p == nullptr || p->as.root == nullptr || buf == nullptr || buflen == 0) {
    return 0;
  }
  size_t n = maps_read(p, 0, buf, buflen > 0 ? buflen - 1 : 0);
  buf[n] = '\0';
  return n;
}

size_t format_cwd(Process* p, char* buf, size_t buflen) {
  if (p == nullptr || p->fds.cwd() == nullptr || buf == nullptr ||
      buflen == 0) {
    return 0;
  }
  if (!vfs.format_path(p->fds.cwd(), buf, buflen)) {
    return 0;
  }
  return strlen(buf);
}

std::string_view trim_sysctl(const char* data, size_t len) {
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

struct SubspaceDirEnt {
  int id = -1;
  std::string name;
};

/* /davewm/events becomes davewm.events. A leading slash is dropped so the
 * directory entry does not start with a dot. */
void proc_channel_name(const std::string& in, char* out, size_t cap) {
  size_t n = 0;
  if (out == nullptr || cap == 0) {
    return;
  }
  size_t i = 0;
  while (i < in.size() && in[i] == '/') {
    i++;
  }
  for (; i < in.size(); i++) {
    if (n + 1 >= cap) {
      break;
    }
    const char c = in[i];
    out[n++] = c == '/' ? '.' : c;
  }
  out[n] = '\0';
}

std::vector<SubspaceDirEnt> subspace_dir_names() {
  std::vector<subspace::ChannelInfo> info;
  subspace::Server::instance().channels().snapshot_info("", &info);
  std::vector<SubspaceDirEnt> names;
  names.reserve(info.size());
  for (const subspace::ChannelInfo& row : info) {
    if (row.channel_id < 0 || row.channel_id > 0xffff) {
      continue;
    }
    char bare[VFS_GUEST_DIR_NAME_MAX];
    proc_channel_name(row.name, bare, sizeof(bare));
    char shown[VFS_GUEST_DIR_NAME_MAX];
    if (bare[0] == '\0') {
      snprintf(shown, sizeof(shown), "ch%d", row.channel_id);
    } else {
      snprintf(shown, sizeof(shown), "%s", bare);
    }
    bool clash = false;
    for (const SubspaceDirEnt& prev : names) {
      if (prev.name == shown) {
        clash = true;
        break;
      }
    }
    if (clash) {
      snprintf(shown, sizeof(shown), "%s.%d", bare[0] != '\0' ? bare : "ch",
               row.channel_id);
    }
    SubspaceDirEnt ent;
    ent.id = row.channel_id;
    ent.name = shown;
    names.push_back(std::move(ent));
  }
  return names;
}

bool subspace_channel_live(uint32_t id) {
  std::vector<subspace::ChannelInfo> info;
  subspace::Server::instance().channels().snapshot_info("", &info);
  for (const subspace::ChannelInfo& row : info) {
    if (row.channel_id == static_cast<int>(id)) {
      return true;
    }
  }
  return false;
}

size_t format_subspace_chan(uint32_t id, char* buf, size_t buflen) {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  std::vector<subspace::ChannelInfo> info;
  std::vector<subspace::ChannelStats> stats;
  auto& table = subspace::Server::instance().channels();
  table.snapshot_info("", &info);
  table.snapshot_stats("", &stats);
  const subspace::ChannelInfo* hit = nullptr;
  for (const subspace::ChannelInfo& row : info) {
    if (row.channel_id == static_cast<int>(id)) {
      hit = &row;
      break;
    }
  }
  if (hit == nullptr) {
    return 0;
  }
  const subspace::ChannelStats* st = nullptr;
  for (const subspace::ChannelStats& row : stats) {
    if (row.name == hit->name) {
      st = &row;
      break;
    }
  }
  const uint64_t messages = st != nullptr ? st->total_messages : 0;
  const uint64_t bytes = st != nullptr ? st->total_bytes : 0;
  const uint64_t drops = st != nullptr ? st->total_drops : 0;
  const int64_t max_message = st != nullptr ? st->max_message_size : 0;
  int n = snprintf(
      buf, buflen,
      "name: %s\nslots: %d\nslot_size: %lld\nreliable: %d\n"
      "publishers: %d\nsubscribers: %d\nmessages: %llu\nbytes: %llu\n"
      "drops: %llu\nmax_message: %lld\n",
      hit->name.c_str(), hit->num_slots,
      static_cast<long long>(hit->slot_size), hit->is_reliable ? 1 : 0,
      hit->num_pubs, hit->num_subs, static_cast<unsigned long long>(messages),
      static_cast<unsigned long long>(bytes),
      static_cast<unsigned long long>(drops),
      static_cast<long long>(max_message));
  if (n < 0 || static_cast<size_t>(n) >= buflen) {
    return 0;
  }
  return static_cast<size_t>(n);
}

size_t format_sysctl(FsNodeId id, char* buf, size_t buflen) {
  const SysctlNode* ent = sysctl_by_id(pid_of(id));
  if (ent == nullptr || buf == nullptr || buflen == 0) {
    return 0;
  }
  const char* text = nullptr;
  char num[32];
  switch (ent->id) {
    case SysctlId::Ostype:
      text = Uts::sysname();
      break;
    case SysctlId::Osrelease:
      text = Uts::release();
      break;
    case SysctlId::Version:
      text = Uts::version();
      break;
    case SysctlId::Hostname:
      text = Uts::nodename();
      break;
    case SysctlId::Domainname:
      text = Uts::domainname();
      break;
    case SysctlId::PidMax:
      u32_to_dec(static_cast<uint32_t>(Process::pid_max()), num, sizeof(num));
      text = num;
      break;
    case SysctlId::ThreadsMax:
      u32_to_dec(static_cast<uint32_t>(scheduler.threads_max()), num,
                 sizeof(num));
      text = num;
      break;
    case SysctlId::NrOpen:
      u32_to_dec(static_cast<uint32_t>(FdTable::nr_open()), num, sizeof(num));
      text = num;
      break;
    case SysctlId::Printk:
      u32_to_dec(klog.console() ? 1u : 0u, num, sizeof(num));
      text = num;
      break;
    case SysctlId::SubspaceSlots:
      u32_to_dec(static_cast<uint32_t>(pipe_geom::slots()), num, sizeof(num));
      text = num;
      break;
    case SysctlId::SubspaceSlotSize:
      u32_to_dec(static_cast<uint32_t>(pipe_geom::slot_size()), num, sizeof(num));
      text = num;
      break;
    case SysctlId::Shmmax:
      u32_to_dec(static_cast<uint32_t>(kSysvShmmax), num, sizeof(num));
      text = num;
      break;
    case SysctlId::Shmall:
      u32_to_dec(static_cast<uint32_t>(kSysvShmmax / 4096u) * kSysvShmmni, num,
                 sizeof(num));
      text = num;
      break;
    case SysctlId::Shmmni:
      u32_to_dec(static_cast<uint32_t>(kSysvShmmni), num, sizeof(num));
      text = num;
      break;
    case SysctlId::Msgmni:
      u32_to_dec(static_cast<uint32_t>(kSysvMsgmni), num, sizeof(num));
      text = num;
      break;
    case SysctlId::Msgmnb:
      u32_to_dec(static_cast<uint32_t>(kSysvMsgmnb), num, sizeof(num));
      text = num;
      break;
    case SysctlId::Msgmax:
      u32_to_dec(static_cast<uint32_t>(kSysvMsgmax), num, sizeof(num));
      text = num;
      break;
    case SysctlId::Sem: {
      int n = snprintf(buf, buflen, "%d %d %d %d\n", kSysvSemmsl,
                       kSysvSemmsl * kSysvSemmni, kSysvSemopm, kSysvSemmni);
      if (n < 0 || static_cast<size_t>(n) >= buflen) {
        return 0;
      }
      return static_cast<size_t>(n);
    }
    case SysctlId::InotifyMaxUserWatches:
      text = "65536";
      break;
    case SysctlId::InotifyMaxUserInstances:
      text = "128";
      break;
    case SysctlId::InotifyMaxQueuedEvents:
      text = "16384";
      break;
  }
  if (text == nullptr) {
    return 0;
  }
  int n = snprintf(buf, buflen, "%s\n", text);
  if (n < 0 || static_cast<size_t>(n) >= buflen) {
    return 0;
  }
  return static_cast<size_t>(n);
}

/* A write replaces the whole value. A trailing newline is optional. */
constexpr size_t k_sysctl_write_max = 128;

KStatus apply_sysctl(FsNodeId id, const char* data, size_t len) {
  const SysctlNode* ent = sysctl_by_id(pid_of(id));
  if (ent == nullptr || !ent->writable || data == nullptr ||
      len > k_sysctl_write_max) {
    return kerr(KError::Inval);
  }
  const bool uts = ent->id == SysctlId::Hostname || ent->id == SysctlId::Domainname;
  if (Process::current != nullptr &&
      (uts ? !Ns::administers(Ns::current_uts())
           : !Ns::capable(Ns::init_user(), Ns::kCapSysAdmin))) {
    return kerr(KError::Perm);
  }
  std::string_view v = trim_sysctl(data, len);
  switch (ent->id) {
    case SysctlId::Hostname:
      return Uts::set_nodename(v);
    case SysctlId::Domainname:
      return Uts::set_domainname(v);
    case SysctlId::PidMax:
    case SysctlId::ThreadsMax:
    case SysctlId::NrOpen: {
      uint64_t n = 0;
      if (!parse_u64(v, &n)) {
        return kerr(KError::Inval);
      }
      if (ent->id == SysctlId::PidMax) {
        return Process::set_pid_max(static_cast<size_t>(n));
      }
      if (ent->id == SysctlId::ThreadsMax) {
        return scheduler.set_threads_max(static_cast<size_t>(n));
      }
      return FdTable::set_nr_open(static_cast<size_t>(n));
    }
    case SysctlId::Printk: {
      uint64_t n = 0;
      if (!parse_u64(v, &n) || n > 8) {
        return kerr(KError::Inval);
      }
      klog.set_console(n > 0);
      return kok();
    }
    case SysctlId::SubspaceSlots:
    case SysctlId::SubspaceSlotSize: {
      uint64_t n = 0;
      if (!parse_u64(v, &n) || n > 0xffffffffu) {
        return kerr(KError::Inval);
      }
      if (ent->id == SysctlId::SubspaceSlots) {
        return pipe_geom::set_slots(static_cast<int>(n));
      }
      return pipe_geom::set_slot_size(static_cast<int64_t>(n));
    }
    default:
      return kerr(KError::Inval);
  }
}

size_t format_node(FsNodeId id, char* buf, size_t buflen) {
  switch (kind_of(id)) {
    case NodeKind::Meminfo:
      return memacct::format_meminfo(buf, buflen);
    case NodeKind::MemAcct:
      return memacct::format_summary(buf, buflen);
    case NodeKind::MemMap:
    case NodeKind::Cpuinfo:
    case NodeKind::Perf:
      return 0; /* generated per read; see read()/read_kernel() */
    case NodeKind::Modules:
      return format_modules(buf, buflen);
    case NodeKind::PciDevices:
      return pci.format_devices(buf, buflen);
    case NodeKind::BlkidDevices:
      return Blkid::format_devices(buf, buflen);
    case NodeKind::Kprof:
      return KProf::format(buf, buflen);
    case NodeKind::Kstat:
      return KStat::format(buf, buflen);
    case NodeKind::Uptime:
      return format_uptime(buf, buflen);
    case NodeKind::Loadavg:
      return format_loadavg(buf, buflen);
    case NodeKind::Cmdline:
      return format_cmdline(buf, buflen);
    case NodeKind::Version:
      return format_version(buf, buflen);
    case NodeKind::Stat:
      return format_stat(buf, buflen);
    case NodeKind::Mounts:
      return vfs.format_mounts(buf, buflen);
    case NodeKind::Filesystems:
      return format_filesystems(buf, buflen);
    case NodeKind::Self:
      return format_self_target(buf, buflen);
    case NodeKind::PidStatus: {
      uint32_t pid = pid_of(id);
      if (Process* p = Process::find(pid); p != nullptr) {
        return format_status(p, buf, buflen);
      }
      return format_kthread_status(find_kthread(pid), buf, buflen);
    }
    case NodeKind::PidComm: {
      uint32_t pid = pid_of(id);
      if (Process* p = Process::find(pid); p != nullptr) {
        return format_comm(p, buf, buflen);
      }
      return format_kthread_comm(find_kthread(pid), buf, buflen);
    }
    case NodeKind::PidStat: {
      uint32_t pid = pid_of(id);
      if (Process* p = Process::find(pid); p != nullptr) {
        return format_pid_stat(p, buf, buflen);
      }
      return format_kthread_stat(find_kthread(pid), buf, buflen);
    }
    case NodeKind::PidCwd:
      return format_cwd(Process::find(pid_of(id)), buf, buflen);
    case NodeKind::PidExe:
      return format_exe(Process::find(pid_of(id)), buf, buflen);
    case NodeKind::PidCmdline: {
      Process* p = Process::find(pid_of(id));
      return p != nullptr ? format_blob(p->cmdline_, buf, buflen) : 0;
    }
    case NodeKind::PidEnviron: {
      Process* p = Process::find(pid_of(id));
      return p != nullptr ? format_blob(p->environ_, buf, buflen) : 0;
    }
    case NodeKind::PidAuxv: {
      Process* p = Process::find(pid_of(id));
      if (p == nullptr || buf == nullptr || buflen == 0) {
        return 0;
      }
      size_t n = p->auxv_.size() * sizeof(uint64_t);
      if (n > buflen) {
        n = buflen;
      }
      if (n > 0) {
        memcpy(buf, p->auxv_.data(), n);
      }
      return n;
    }
    case NodeKind::PidOomScore: {
      Process* p = Process::find(pid_of(id));
      if (p == nullptr || buf == nullptr || buflen == 0) {
        return 0;
      }
      int n = snprintf(buf, buflen, "%u\n", OomKiller::score(*p));
      return n > 0 ? (static_cast<size_t>(n) < buflen ? static_cast<size_t>(n)
                                                      : buflen - 1)
                   : 0;
    }
    case NodeKind::PidOomScoreAdj: {
      Process* p = Process::find(pid_of(id));
      if (p == nullptr || buf == nullptr || buflen == 0) {
        return 0;
      }
      int n = snprintf(buf, buflen, "%d\n", static_cast<int>(p->oom_score_adj));
      return n > 0 ? (static_cast<size_t>(n) < buflen ? static_cast<size_t>(n)
                                                      : buflen - 1)
                   : 0;
    }
    case NodeKind::PidMaps:
      return 0; /* generated per read; see read()/read_kernel() */
    case NodeKind::PidCgroup: {
      char path[256];
      size_t n = CgroupCtl::format_path(Process::find(pid_of(id)), path,
                                        sizeof(path));
      if (n == 0 || buf == nullptr || buflen == 0) {
        return 0;
      }
      /* Linux v2: "0::<path>\n" */
      size_t used = 0;
      if (buflen > 4) {
        buf[0] = '0';
        buf[1] = ':';
        buf[2] = ':';
        used = 3;
        size_t copy = n;
        if (used + copy >= buflen) {
          copy = buflen - used - 1;
        }
        memcpy(buf + used, path, copy);
        used += copy;
        buf[used] = '\0';
      }
      return used;
    }
    case NodeKind::Sysctl:
      return format_sysctl(id, buf, buflen);
    case NodeKind::SysvipcShm:
      return sysvipc_format_shm(buf, buflen);
    case NodeKind::SysvipcMsg:
      return sysvipc_format_msg(buf, buflen);
    case NodeKind::SysvipcSem:
      return sysvipc_format_sem(buf, buflen);
    case NodeKind::SubspaceChan:
      return format_subspace_chan(pid_of(id), buf, buflen);
    case NodeKind::TaskTidStatus:
      return format_task_status(find_user_thread_sched(pid_of(id)), buf,
                                buflen);
    case NodeKind::TaskTidComm:
      return format_task_comm(find_user_thread_sched(pid_of(id)), buf, buflen);
    case NodeKind::TaskTidStat:
      return format_task_stat(find_user_thread_sched(pid_of(id)), buf, buflen);
    case NodeKind::PidNsMnt:
    case NodeKind::PidNsUts:
    case NodeKind::PidNsIpc:
    case NodeKind::PidNsPid:
    case NodeKind::PidNsNet:
    case NodeKind::PidNsUser:
    case NodeKind::PidNsCgroup:
    case NodeKind::PidNsTime:
      return Ns::format_link(Process::find(pid_of(id)),
                             ns_type_of_kind(kind_of(id)), buf, buflen);
    case NodeKind::PidUidMap: {
      Process* p = Process::find(pid_of(id));
      UserNamespace* user =
          p != nullptr && p->ns_.attached() ? p->ns_.user.get() : nullptr;
      return user != nullptr ? user->uid_map().format(buf, buflen) : 0;
    }
    case NodeKind::PidGidMap: {
      Process* p = Process::find(pid_of(id));
      UserNamespace* user =
          p != nullptr && p->ns_.attached() ? p->ns_.user.get() : nullptr;
      return user != nullptr ? user->gid_map().format(buf, buflen) : 0;
    }
    case NodeKind::PidSetgroups: {
      Process* p = Process::find(pid_of(id));
      UserNamespace* user =
          p != nullptr && p->ns_.attached() ? p->ns_.user.get() : nullptr;
      if (user == nullptr || buf == nullptr || buflen == 0) {
        return 0;
      }
      const char* text = user->setgroups_allowed() ? "allow\n" : "deny\n";
      size_t n = user->setgroups_allowed() ? 6 : 5;
      if (n >= buflen) {
        n = buflen - 1;
      }
      memcpy(buf, text, n);
      buf[n] = '\0';
      return n;
    }
    case NodeKind::PidTimens: {
      Process* p = Process::find(pid_of(id));
      TimeNamespace* time =
          p != nullptr && p->ns_.attached() ? p->ns_.time.get() : nullptr;
      return time != nullptr ? time->format(buf, buflen) : 0;
    }
    default:
      return 0;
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

bool node_exists(FsNodeId id) {
  switch (kind_of(id)) {
    case NodeKind::Root:
    case NodeKind::Meminfo:
    case NodeKind::MemAcct:
    case NodeKind::MemMap:
    case NodeKind::Cpuinfo:
    case NodeKind::Modules:
    case NodeKind::PciDevices:
    case NodeKind::BlkidDevices:
    case NodeKind::Kprof:
    case NodeKind::Kstat:
    case NodeKind::Perf:
    case NodeKind::Uptime:
    case NodeKind::Loadavg:
    case NodeKind::Cmdline:
    case NodeKind::Version:
    case NodeKind::Stat:
    case NodeKind::Mounts:
    case NodeKind::Filesystems:
    case NodeKind::Self:
      return true;
    case NodeKind::PidDir:
    case NodeKind::PidStatus:
    case NodeKind::PidComm:
    case NodeKind::PidStat:
      return pid_dir_exists(pid_of(id));
    case NodeKind::PidCwd: {
      Process* p = Process::find(pid_of(id));
      return Ns::visible_in_current_pidns(p) && p->fds.cwd() != nullptr;
    }
    case NodeKind::PidExe:
      return Ns::visible_in_current_pidns(Process::find(pid_of(id))) &&
             pid_entry_visible(pid_of(id), NodeKind::PidExe);
    case NodeKind::PidCmdline:
    case NodeKind::PidEnviron:
    case NodeKind::PidAuxv:
    case NodeKind::PidOomScore:
    case NodeKind::PidOomScoreAdj:
    case NodeKind::PidMaps:
    case NodeKind::PidFdDir:
    case NodeKind::PidFdInfoDir:
    case NodeKind::PidFdInfo:
    case NodeKind::PidFd:
    case NodeKind::TaskDir:
    case NodeKind::PidNsDir:
    case NodeKind::PidUidMap:
    case NodeKind::PidGidMap:
    case NodeKind::PidSetgroups:
    case NodeKind::PidTimens:
    case NodeKind::PidCgroup:
    case NodeKind::PidNsMnt:
    case NodeKind::PidNsUts:
    case NodeKind::PidNsIpc:
    case NodeKind::PidNsPid:
    case NodeKind::PidNsNet:
    case NodeKind::PidNsUser:
    case NodeKind::PidNsCgroup:
    case NodeKind::PidNsTime:
      return Ns::visible_in_current_pidns(Process::find(pid_of(id)));
    case NodeKind::TaskTidDir:
    case NodeKind::TaskTidStatus:
    case NodeKind::TaskTidComm:
    case NodeKind::TaskTidStat:
      return find_user_thread_sched(pid_of(id)) != nullptr;
    case NodeKind::SysDir:
    case NodeKind::SysKernelDir:
    case NodeKind::SysFsDir:
    case NodeKind::SysFsInotifyDir:
    case NodeKind::SysvipcDir:
    case NodeKind::SysvipcShm:
    case NodeKind::SysvipcMsg:
    case NodeKind::SysvipcSem:
    case NodeKind::SubspaceDir:
      return true;
    case NodeKind::Sysctl:
      return sysctl_by_id(pid_of(id)) != nullptr;
    case NodeKind::SubspaceChan:
      return subspace_channel_live(pid_of(id));
    default:
      return false;
  }
}

}  // namespace

ProcFs procfs;

FsNodeId ProcFs::root_id() const { return make_id(NodeKind::Root); }

bool ProcFs::is_fd_dir(FsNodeId id) const {
  return kind_of(id) == NodeKind::PidFdDir ||
         kind_of(id) == NodeKind::PidFdInfoDir;
}

Vnode* ProcFs::pin_fd_dir(FsNodeId id) {
  Process* p = Process::find(pid_of(id));
  if (!p || !p->fds.root()) return nullptr;
  auto& dir = kind_of(id) == NodeKind::PidFdDir ? p->proc_fd_dir_
                                               : p->proc_fdinfo_dir_;
  if (!dir) {
    dir = Vnode::create(VnodeKind::Dir, "", nullptr, 0);
    if (dir) dir->set_fs(this, id);
  }
  return dir.get();
}

void ProcFs::retire_fd_dirs(Process& p) {
  // A shared chroot, cwd or open directory may keep the vnode alive after
  // reaping. Leave it on procfs but with a permanently unresolvable inode.
  const auto dead = make_id(NodeKind::Invalid, p.id);
  if (p.proc_fd_dir_) p.proc_fd_dir_->set_fs(this, dead);
  if (p.proc_fdinfo_dir_) p.proc_fdinfo_dir_->set_fs(this, dead);
}

bool ProcFs::is_fd_link(FsNodeId id) const {
  return kind_of(id) == NodeKind::PidFd;
}

KStatus ProcFs::fd_status(const Vnode& link, DaveWireStatus* out) const {
  Process* p = Process::find(pid_of(link.fs_id()));
  uint32_t fd = 0;
  if (!p || !link.parent() || link.parent() != p->proc_fd_dir_.get() ||
      !parse_open_fd(p, link.name(), &fd)) return kerr(KError::NotFound);
  if (p != Process::current) return kerr(KError::Acces);
  auto file = p->fds.file_ref(static_cast<int>(fd));
  return file->fill_status(out);
}

bool ProcFs::is_fdinfo(FsNodeId id) const {
  return kind_of(id) == NodeKind::PidFdInfo;
}

KResult<int64_t> ProcFs::read_fdinfo(const Vnode& node, size_t offset,
                                     uintptr_t user_buf, size_t len) const {
  Process* p = Process::find(pid_of(node.fs_id()));
  uint32_t fd = 0;
  if (!p || p != Process::current || !node.parent() ||
      node.parent() != p->proc_fdinfo_dir_.get() ||
      !parse_open_fd(p, node.name(), &fd)) {
    return kerr_t<int64_t>(KError::NotFound);
  }
  File* f = p->fds.file(static_cast<int>(fd));
  char text[80];
  int n = snprintf(text, sizeof(text), "pos:\t%lld\nflags:\t0%o\n",
                   static_cast<long long>(f->position()),
                   static_cast<unsigned>(f->status_flags()));
  if (n <= 0 || offset >= static_cast<size_t>(n)) return int64_t{0};
  size_t left = static_cast<size_t>(n) - offset;
  if (len > left) len = left;
  if (!UAccess::copyout(user_buf, text + offset, len))
    return kerr_t<int64_t>(KError::Fault);
  return static_cast<int64_t>(len);
}

KResult<FsNodeId> ProcFs::lookup_at(FsNodeId dir, std::string_view name) const {
  if (name == ".") {
    return dir;
  }
  NodeKind k = kind_of(dir);
  if (name == "..") {
    switch (k) {
      case NodeKind::Root:
        return dir;
      case NodeKind::PidDir:
        return make_id(NodeKind::Root);
      case NodeKind::PidFdDir:
      case NodeKind::PidFdInfoDir:
      case NodeKind::TaskDir:
      case NodeKind::PidNsDir:
        return make_id(NodeKind::PidDir, pid_of(dir));
      case NodeKind::TaskTidDir: {
        Thread* t = find_user_thread_sched(pid_of(dir));
        if (t == nullptr || t->proc == nullptr) {
          return kerr_t<FsNodeId>(KError::NotFound);
        }
        return make_id(NodeKind::TaskDir, t->proc->id);
      }
      case NodeKind::Meminfo:
      case NodeKind::MemAcct:
      case NodeKind::MemMap:
      case NodeKind::Cpuinfo:
      case NodeKind::Modules:
      case NodeKind::PciDevices:
      case NodeKind::BlkidDevices:
      case NodeKind::Kprof:
      case NodeKind::Kstat:
      case NodeKind::Perf:
      case NodeKind::Uptime:
      case NodeKind::Loadavg:
      case NodeKind::Cmdline:
      case NodeKind::Version:
      case NodeKind::Stat:
      case NodeKind::Mounts:
      case NodeKind::Filesystems:
      case NodeKind::Self:
      case NodeKind::PidStatus:
      case NodeKind::PidComm:
      case NodeKind::PidStat:
      case NodeKind::PidCwd:
      case NodeKind::PidExe:
      case NodeKind::PidCmdline:
      case NodeKind::PidEnviron:
      case NodeKind::PidAuxv:
      case NodeKind::PidOomScore:
      case NodeKind::PidOomScoreAdj:
      case NodeKind::PidMaps:
      case NodeKind::PidUidMap:
      case NodeKind::PidGidMap:
      case NodeKind::PidSetgroups:
      case NodeKind::PidTimens:
      case NodeKind::PidCgroup:
      case NodeKind::PidNsMnt:
      case NodeKind::PidNsUts:
      case NodeKind::PidNsIpc:
      case NodeKind::PidNsPid:
      case NodeKind::PidNsNet:
      case NodeKind::PidNsUser:
      case NodeKind::PidNsCgroup:
      case NodeKind::PidNsTime:
      case NodeKind::TaskTidStatus:
      case NodeKind::TaskTidComm:
      case NodeKind::TaskTidStat:
        return make_id(NodeKind::Root); /* should not lookup .. on files */
      case NodeKind::PidFd:
        return make_id(NodeKind::PidFdDir, pid_of(dir));
      case NodeKind::SysDir:
        return make_id(NodeKind::Root);
      case NodeKind::SysKernelDir:
      case NodeKind::SysFsDir:
        return make_id(NodeKind::SysDir);
      case NodeKind::SysFsInotifyDir:
        return make_id(NodeKind::SysFsDir);
      case NodeKind::Sysctl:
        return sysctl_is_inotify(pid_of(dir))
                   ? make_id(NodeKind::SysFsInotifyDir)
                   : make_id(NodeKind::SysKernelDir);
      case NodeKind::SysvipcDir:
        return make_id(NodeKind::Root);
      case NodeKind::SysvipcShm:
      case NodeKind::SysvipcMsg:
      case NodeKind::SysvipcSem:
        return make_id(NodeKind::SysvipcDir);
      case NodeKind::SubspaceDir:
        return make_id(NodeKind::Root);
      case NodeKind::SubspaceChan:
        return make_id(NodeKind::SubspaceDir);
      default:
        return kerr_t<FsNodeId>(KError::NotFound);
    }
  }

  if (k == NodeKind::Root) {
    for (const NamedNode& ent : k_root_nodes) {
      if (name == ent.name) {
        return make_id(ent.kind);
      }
    }
    uint32_t pid = 0;
    if (parse_u32(name, &pid)) {
      if (Process* p = proc_from_visible_name(pid); p != nullptr) {
        return make_id(NodeKind::PidDir, p->id);
      }
      if (find_kthread(pid) != nullptr) {
        return make_id(NodeKind::PidDir, pid);
      }
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::PidDir) {
    uint32_t pid = pid_of(dir);
    if (!pid_dir_exists(pid)) {
      return kerr_t<FsNodeId>(KError::NotFound);
    }
    const bool is_proc = Process::find(pid) != nullptr;
    const size_t nents = is_proc ? k_pid_node_count : k_kthread_pid_ents;
    for (size_t i = 0; i < nents; i++) {
      if (name == k_pid_nodes[i].name) {
        if (!pid_entry_visible(pid, k_pid_nodes[i].kind)) {
          return kerr_t<FsNodeId>(KError::NotFound);
        }
        return make_id(k_pid_nodes[i].kind, pid);
      }
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::PidNsDir) {
    uint32_t pid = pid_of(dir);
    if (Process::find(pid) == nullptr) {
      return kerr_t<FsNodeId>(KError::NotFound);
    }
    for (const NamedNode& ent : k_ns_nodes) {
      if (name == ent.name) {
        return make_id(ent.kind, pid);
      }
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (is_fd_dir(dir)) {
    uint32_t pid = pid_of(dir);
    uint32_t fd = 0;
    if (k == NodeKind::PidFdInfoDir && Process::find(pid) != Process::current)
      return kerr_t<FsNodeId>(KError::Acces);
    if (!parse_open_fd(Process::find(pid), name, &fd)) {
      return kerr_t<FsNodeId>(KError::NotFound);
    }
    return make_id(k == NodeKind::PidFdDir ? NodeKind::PidFd
                                           : NodeKind::PidFdInfo, pid);
  }

  if (k == NodeKind::TaskDir) {
    uint32_t pid = pid_of(dir);
    Process* p = Process::find(pid);
    if (p == nullptr) {
      return kerr_t<FsNodeId>(KError::NotFound);
    }
    uint32_t local_tid = 0;
    if (!parse_u32(name, &local_tid)) {
      return kerr_t<FsNodeId>(KError::NotFound);
    }
    Thread* t = find_live_proc_thread(p, local_tid);
    if (t == nullptr) {
      return kerr_t<FsNodeId>(KError::NotFound);
    }
    return make_id(NodeKind::TaskTidDir, t->id);
  }

  if (k == NodeKind::TaskTidDir) {
    Thread* t = find_user_thread_sched(pid_of(dir));
    if (t == nullptr) {
      return kerr_t<FsNodeId>(KError::NotFound);
    }
    uint32_t sid = pid_of(dir);
    if (name == "status") {
      return make_id(NodeKind::TaskTidStatus, sid);
    }
    if (name == "comm") {
      return make_id(NodeKind::TaskTidComm, sid);
    }
    if (name == "stat") {
      return make_id(NodeKind::TaskTidStat, sid);
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::SysDir) {
    if (name == "kernel") {
      return make_id(NodeKind::SysKernelDir);
    }
    if (name == "fs") {
      return make_id(NodeKind::SysFsDir);
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::SysFsDir) {
    if (name == "inotify") {
      return make_id(NodeKind::SysFsInotifyDir);
    }
    if (name == "nr_open") {
      return make_id(NodeKind::Sysctl, static_cast<uint32_t>(SysctlId::NrOpen));
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::SysFsInotifyDir) {
    const SysctlNode* ent = inotify_sysctl_by_name(name);
    if (ent == nullptr) {
      return kerr_t<FsNodeId>(KError::NotFound);
    }
    return make_id(NodeKind::Sysctl, static_cast<uint32_t>(ent->id));
  }

  if (k == NodeKind::SysvipcDir) {
    if (name == "shm") {
      return make_id(NodeKind::SysvipcShm);
    }
    if (name == "msg") {
      return make_id(NodeKind::SysvipcMsg);
    }
    if (name == "sem") {
      return make_id(NodeKind::SysvipcSem);
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::SysKernelDir) {
    const SysctlNode* ent = sysctl_by_name(name);
    if (ent == nullptr) {
      return kerr_t<FsNodeId>(KError::NotFound);
    }
    return make_id(NodeKind::Sysctl, static_cast<uint32_t>(ent->id));
  }

  if (k == NodeKind::SubspaceDir) {
    for (const SubspaceDirEnt& ent : subspace_dir_names()) {
      if (name == ent.name) {
        return make_id(NodeKind::SubspaceChan, static_cast<uint32_t>(ent.id));
      }
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  return kerr_t<FsNodeId>(KError::NotFound);
}

KStatus ProcFs::mkdir_at(FsNodeId, std::string_view) { return rofs(); }
KResult<FsNodeId> ProcFs::create_file_at(FsNodeId, std::string_view) {
  return kerr_t<FsNodeId>(KError::Inval);
}
KResult<FsNodeId> ProcFs::create_special_at(FsNodeId, std::string_view,
                                            uint32_t, uint32_t) {
  return kerr_t<FsNodeId>(KError::Inval);
}
KResult<FsNodeId> ProcFs::create_symlink_at(FsNodeId, std::string_view,
                                            std::string_view) {
  return kerr_t<FsNodeId>(KError::Inval);
}
KStatus ProcFs::hardlink_at(FsNodeId, std::string_view, FsNodeId) {
  return rofs();
}
KStatus ProcFs::unlink_at(FsNodeId, std::string_view) { return rofs(); }
KStatus ProcFs::truncate(FsNodeId id, uint32_t) {
  NodeKind k = kind_of(id);
  if (k == NodeKind::PidComm || k == NodeKind::TaskTidComm ||
      k == NodeKind::PidOomScoreAdj) {
    return kok();
  }
  return rofs();
}
KStatus ProcFs::set_mode(FsNodeId, uint32_t) { return rofs(); }
KStatus ProcFs::set_mtime(FsNodeId, int64_t) { return rofs(); }

uint32_t ProcFs::inode_mode(FsNodeId id) const {
  if (!node_exists(id)) {
    return 0;
  }
  switch (kind_of(id)) {
    case NodeKind::Root:
    case NodeKind::PidDir:
    case NodeKind::PidFdDir:
    case NodeKind::PidFdInfoDir:
    case NodeKind::TaskDir:
    case NodeKind::PidNsDir:
    case NodeKind::TaskTidDir:
    case NodeKind::SysDir:
    case NodeKind::SysKernelDir:
    case NodeKind::SysFsDir:
    case NodeKind::SysFsInotifyDir:
    case NodeKind::SysvipcDir:
    case NodeKind::SubspaceDir:
      return VFS_S_IFDIR | 0555;
    case NodeKind::PidFdInfo:
      return VFS_S_IFREG | 0400;
    case NodeKind::Self:
    case NodeKind::PidFd:
    case NodeKind::PidNsMnt:
    case NodeKind::PidNsUts:
    case NodeKind::PidNsIpc:
    case NodeKind::PidNsPid:
    case NodeKind::PidNsNet:
    case NodeKind::PidNsUser:
    case NodeKind::PidNsCgroup:
    case NodeKind::PidNsTime:
      return VFS_S_IFLNK | 0777;
    case NodeKind::Meminfo:
    case NodeKind::MemAcct:
    case NodeKind::MemMap:
    case NodeKind::Cpuinfo:
    case NodeKind::Modules:
    case NodeKind::PciDevices:
    case NodeKind::BlkidDevices:
    case NodeKind::PidStatus:
    case NodeKind::TaskTidStatus:
    case NodeKind::TaskTidStat:
      return VFS_S_IFREG | 0444;
    case NodeKind::PidComm:
    case NodeKind::TaskTidComm:
    case NodeKind::PidOomScoreAdj:
      return VFS_S_IFREG | 0644;
    case NodeKind::Kprof:
    case NodeKind::Kstat:
    case NodeKind::Perf:
    case NodeKind::PidUidMap:
    case NodeKind::PidGidMap:
    case NodeKind::PidSetgroups:
      return VFS_S_IFREG | 0666;
    case NodeKind::Uptime:
    case NodeKind::Loadavg:
    case NodeKind::Cmdline:
    case NodeKind::Version:
    case NodeKind::Stat:
    case NodeKind::Mounts:
    case NodeKind::Filesystems:
    case NodeKind::PidStat:
    case NodeKind::PidCmdline:
    case NodeKind::PidEnviron:
    case NodeKind::PidAuxv:
    case NodeKind::PidOomScore:
    case NodeKind::PidMaps:
    case NodeKind::PidTimens:
    case NodeKind::PidCgroup:
    case NodeKind::SubspaceChan:
    case NodeKind::SysvipcShm:
    case NodeKind::SysvipcMsg:
    case NodeKind::SysvipcSem:
      return VFS_S_IFREG | 0444;
    case NodeKind::Sysctl: {
      const SysctlNode* ent = sysctl_by_id(pid_of(id));
      if (ent != nullptr && ent->writable) {
        return VFS_S_IFREG | 0644;
      }
      return VFS_S_IFREG | 0444;
    }
    case NodeKind::PidCwd:
    case NodeKind::PidExe:
      return VFS_S_IFLNK | 0777;
    default:
      return 0;
  }
}

KStatus ProcFs::inode_status(FsNodeId id, DaveWireStatus* out) const {
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  uint32_t mode = inode_mode(id);
  if (mode == 0) {
    return kerr(KError::NotFound);
  }
  memset(out, 0, sizeof(*out));
  out->device = 3; /* synthetic procfs */
  out->inode = id;
  out->mode = mode;
  out->hard_link_count = (mode & VFS_S_IFMT) == VFS_S_IFDIR ? 2 : 1;
  /* Linux /proc/PID/task nlink is 2 + live threads. Chromium's
   * ThreadHelpers::IsSingleThreaded CHECKs st_nlink >= 3. */
  if (kind_of(id) == NodeKind::TaskDir) {
    Process* p = Process::find(pid_of(id));
    uint64_t nlink = 2;
    if (p != nullptr) {
      for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
        if (t->state == THREAD_UNUSED) {
          continue;
        }
        nlink++;
      }
    }
    out->hard_link_count = nlink;
  }
  int64_t now = static_cast<int64_t>(timer.realtime_ns());
  out->access_time_ns = now;
  out->modification_time_ns = now;
  out->status_change_time_ns = now;
  if (kind_of(id) == NodeKind::MemMap) {
    out->size = memacct::map_size();
  } else if (kind_of(id) == NodeKind::Cpuinfo) {
    out->size = read_cpuinfo(0, nullptr, 0);
  } else if (kind_of(id) == NodeKind::Perf) {
    out->size = Perf::size();
  } else if (kind_of(id) == NodeKind::PidMaps) {
    out->size = maps_read(Process::find(pid_of(id)), 0, nullptr, 0);
  } else if ((mode & VFS_S_IFMT) == VFS_S_IFREG ||
             (mode & VFS_S_IFMT) == VFS_S_IFLNK) {
    char tmp[k_proc_text];
    out->size = format_node(id, tmp, sizeof(tmp));
  }
  return kok();
}

KResult<size_t> ProcFs::child_name(FsNodeId dir, FsNodeId child, char* out,
                                   size_t out_len) const {
  if (out == nullptr || out_len == 0) {
    return kerr_t<size_t>(KError::Inval);
  }
  NodeKind dk = kind_of(dir);
  NodeKind ck = kind_of(child);
  const char* lit = nullptr;
  if (dk == NodeKind::Root) {
    for (const NamedNode& ent : k_root_nodes) {
      if (ck == ent.kind) {
        lit = ent.name;
        break;
      }
    }
    if (lit == nullptr && ck == NodeKind::PidDir) {
      Process* p = Process::find(pid_of(child));
      uint32_t vis = p != nullptr ? Ns::visible_pid(p) : pid_of(child);
      size_t n = u32_to_dec(vis, out, out_len);
      return n;
    }
  } else if (dk == NodeKind::PidDir && pid_of(dir) == pid_of(child)) {
    for (const NamedNode& ent : k_pid_nodes) {
      if (ck == ent.kind) {
        lit = ent.name;
        break;
      }
    }
  } else if (dk == NodeKind::PidNsDir && pid_of(dir) == pid_of(child)) {
    for (const NamedNode& ent : k_ns_nodes) {
      if (ck == ent.kind) {
        lit = ent.name;
        break;
      }
    }
  } else if (dk == NodeKind::TaskDir && ck == NodeKind::TaskTidDir) {
    Thread* t = find_user_thread_sched(pid_of(child));
    if (t == nullptr || t->proc == nullptr || t->proc->id != pid_of(dir)) {
      return kerr_t<size_t>(KError::NotFound);
    }
    size_t n = u32_to_dec(visible_tid(t), out, out_len);
    return n;
  } else if (dk == NodeKind::TaskTidDir && pid_of(dir) == pid_of(child)) {
    if (ck == NodeKind::TaskTidStatus) {
      lit = "status";
    } else if (ck == NodeKind::TaskTidComm) {
      lit = "comm";
    } else if (ck == NodeKind::TaskTidStat) {
      lit = "stat";
    }
  } else if (dk == NodeKind::SysDir && ck == NodeKind::SysKernelDir) {
    lit = "kernel";
  } else if (dk == NodeKind::SysDir && ck == NodeKind::SysFsDir) {
    lit = "fs";
  } else if (dk == NodeKind::SysFsDir && ck == NodeKind::SysFsInotifyDir) {
    lit = "inotify";
  } else if (dk == NodeKind::SysFsDir && ck == NodeKind::Sysctl &&
             pid_of(child) == static_cast<uint32_t>(SysctlId::NrOpen)) {
    lit = "nr_open";
  } else if (dk == NodeKind::SysFsInotifyDir && ck == NodeKind::Sysctl) {
    const SysctlNode* ent = sysctl_by_id(pid_of(child));
    if (ent == nullptr) {
      return kerr_t<size_t>(KError::NotFound);
    }
    lit = ent->name;
  } else if (dk == NodeKind::SysvipcDir && ck == NodeKind::SysvipcShm) {
    lit = "shm";
  } else if (dk == NodeKind::SysvipcDir && ck == NodeKind::SysvipcMsg) {
    lit = "msg";
  } else if (dk == NodeKind::SysvipcDir && ck == NodeKind::SysvipcSem) {
    lit = "sem";
  } else if (dk == NodeKind::SysKernelDir && ck == NodeKind::Sysctl) {
    const SysctlNode* ent = sysctl_by_id(pid_of(child));
    if (ent == nullptr) {
      return kerr_t<size_t>(KError::NotFound);
    }
    lit = ent->name;
  } else if (dk == NodeKind::SubspaceDir && ck == NodeKind::SubspaceChan) {
    for (const SubspaceDirEnt& ent : subspace_dir_names()) {
      if (ent.id == static_cast<int>(pid_of(child))) {
        size_t n = ent.name.size();
        if (n >= out_len) {
          n = out_len - 1;
        }
        if (n > 0) {
          memcpy(out, ent.name.data(), n);
        }
        out[n] = '\0';
        return n;
      }
    }
    return kerr_t<size_t>(KError::NotFound);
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

KResult<size_t> ProcFs::readlink_at(FsNodeId id, std::string_view name,
                                    char* buf, size_t cap) const {
  if (kind_of(id) != NodeKind::PidFd) {
    return read_kernel(id, 0, buf, cap);
  }
  Process* p = Process::find(pid_of(id));
  uint32_t fd = 0;
  if (!parse_open_fd(p, name, &fd)) {
    return kerr_t<size_t>(KError::NotFound);
  }
  return format_fd_target(p, static_cast<int>(fd), buf, cap);
}

KResult<size_t> ProcFs::read_kernel(FsNodeId id, size_t offset, void* kbuf,
                                    size_t len) const {
  if (kbuf == nullptr) {
    return kerr_t<size_t>(KError::Inval);
  }
  if (kind_of(id) == NodeKind::MemMap) {
    return memacct::map_read(offset, kbuf, len);
  }
  if (kind_of(id) == NodeKind::Cpuinfo) {
    return read_cpuinfo(offset, static_cast<char*>(kbuf), len);
  }
  if (kind_of(id) == NodeKind::Perf) {
    return Perf::read(offset, kbuf, len);
  }
  if (kind_of(id) == NodeKind::PidMaps) {
    return maps_read(Process::find(pid_of(id)), offset, static_cast<char*>(kbuf),
                     len);
  }
  char tmp[k_proc_text];
  size_t total = format_node(id, tmp, sizeof(tmp));
  if (offset >= total) {
    return size_t{0};
  }
  size_t avail = total - offset;
  size_t n = len < avail ? len : avail;
  memcpy(kbuf, tmp + offset, n);
  return n;
}

KResult<int64_t> ProcFs::read(FsNodeId id, size_t offset, uintptr_t user_buf,
                              size_t len) const {
  if (kind_of(id) == NodeKind::MemMap || kind_of(id) == NodeKind::Cpuinfo ||
      kind_of(id) == NodeKind::Perf || kind_of(id) == NodeKind::PidMaps) {
    char chunk[2048];
    size_t done = 0;
    while (done < len) {
      size_t want = len - done < sizeof(chunk) ? len - done : sizeof(chunk);
      size_t got = 0;
      if (kind_of(id) == NodeKind::Cpuinfo) {
        got = read_cpuinfo(offset + done, chunk, want);
      } else if (kind_of(id) == NodeKind::Perf) {
        got = Perf::read(offset + done, chunk, want);
      } else if (kind_of(id) == NodeKind::PidMaps) {
        got = maps_read(Process::find(pid_of(id)), offset + done, chunk, want);
      } else {
        got = memacct::map_read(offset + done, chunk, want);
      }
      if (got == 0) {
        break;
      }
      if (!UAccess::copyout(user_buf + done, chunk, got)) {
        return kerr_t<int64_t>(KError::Fault);
      }
      done += got;
    }
    return static_cast<int64_t>(done);
  }
  char tmp[k_proc_text];
  size_t total = format_node(id, tmp, sizeof(tmp));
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

namespace {

bool kprof_cmd_is_reset(const char* data, size_t len) {
  while (len > 0 && (data[0] == ' ' || data[0] == '\t')) {
    data++;
    len--;
  }
  while (len > 0 &&
         (data[len - 1] == '\n' || data[len - 1] == '\r' ||
          data[len - 1] == ' ' || data[len - 1] == '\t')) {
    len--;
  }
  return len == 5 && data[0] == 'r' && data[1] == 'e' && data[2] == 's' &&
         data[3] == 'e' && data[4] == 't';
}

}  // namespace

KResult<int64_t> ProcFs::write(FsNodeId id, size_t offset, uintptr_t user_buf,
                               size_t len) {
  NodeKind wk = kind_of(id);
  if (wk == NodeKind::PidComm || wk == NodeKind::TaskTidComm) {
    Process* cur = Process::current;
    Process* target = nullptr;
    if (wk == NodeKind::PidComm) {
      target = Process::find(pid_of(id));
    } else if (Thread* t = find_user_thread_sched(pid_of(id)); t != nullptr) {
      target = t->proc;
    }
    if (target == nullptr || cur == nullptr) {
      return kerr_t<int64_t>(KError::NotFound);
    }
    if (target != cur) {
      return kerr_t<int64_t>(KError::Perm);
    }
    if (len == 0) {
      return int64_t{0};
    }
    if (offset != 0) {
      return kerr_t<int64_t>(KError::Inval);
    }
    constexpr size_t kMaxName = sizeof(target->name) - 1;
    const size_t n = len < kMaxName ? len : kMaxName;
    char tmp[sizeof(target->name)]{};
    if (!UAccess::copyin(tmp, user_buf, n)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    size_t out_len = 0;
    while (out_len < n && tmp[out_len] != '\0' && tmp[out_len] != '\n') {
      ++out_len;
    }
    /* Zero-pad and copy the whole buffer, like PR_SET_NAME, so no stale
     * tail of the previous name survives past the new NUL. */
    char newname[sizeof(tmp)]{};
    memcpy(newname, tmp, out_len);
    memcpy(target->name, newname, sizeof(newname));
    return static_cast<int64_t>(len);
  }
  if (wk == NodeKind::PidOomScoreAdj) {
    Process* cur = Process::current;
    Process* target = Process::find(pid_of(id));
    if (target == nullptr || cur == nullptr) {
      return kerr_t<int64_t>(KError::NotFound);
    }
    if (target != cur && cur->euid() != 0) {
      return kerr_t<int64_t>(KError::Perm);
    }
    if (len == 0) {
      return int64_t{0};
    }
    if (offset != 0 || len >= 32) {
      return kerr_t<int64_t>(KError::Inval);
    }
    char tmp[32]{};
    if (!UAccess::copyin(tmp, user_buf, len)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    size_t i = 0;
    while (i < len && (tmp[i] == ' ' || tmp[i] == '\t')) ++i;
    bool neg = false;
    if (i < len && (tmp[i] == '-' || tmp[i] == '+')) {
      neg = (tmp[i] == '-');
      ++i;
    }
    if (i >= len || tmp[i] < '0' || tmp[i] > '9') {
      return kerr_t<int64_t>(KError::Inval);
    }
    int64_t val = 0;
    while (i < len && tmp[i] >= '0' && tmp[i] <= '9') {
      val = val * 10 + (tmp[i] - '0');
      if (val > 10000) return kerr_t<int64_t>(KError::Inval);
      ++i;
    }
    while (i < len && (tmp[i] == ' ' || tmp[i] == '\t' || tmp[i] == '\n' ||
                       tmp[i] == '\r' || tmp[i] == '\0')) {
      ++i;
    }
    if (i != len) {
      return kerr_t<int64_t>(KError::Inval);
    }
    if (neg) val = -val;
    if (val < OomKiller::kScoreAdjMin || val > OomKiller::kScoreAdjMax) {
      return kerr_t<int64_t>(KError::Inval);
    }
    if (val < target->oom_score_adj && cur->euid() != 0) {
      return kerr_t<int64_t>(KError::Perm);
    }
    target->oom_score_adj = static_cast<int16_t>(val);
    return static_cast<int64_t>(len);
  }
  if (wk == NodeKind::PidUidMap || wk == NodeKind::PidGidMap ||
      wk == NodeKind::PidSetgroups || wk == NodeKind::PidTimens) {
    Process* target = Process::find(pid_of(id));
    Process* cur = Process::current;
    if (target == nullptr || !target->ns_.attached() || cur == nullptr) {
      return kerr_t<int64_t>(KError::NotFound);
    }
    if (!Ns::visible_in_current_pidns(target)) {
      return kerr_t<int64_t>(KError::Perm);
    }
    if (len == 0) {
      return int64_t{0};
    }
    if (offset != 0 || len > 256) {
      return kerr_t<int64_t>(KError::Inval);
    }
    char tmp[257];
    if (!UAccess::copyin(tmp, user_buf, len)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    tmp[len] = '\0';
    UserNamespace* user = target->ns_.user.get();
    TimeNamespace* time = target->ns_.time.get();
    if (wk == NodeKind::PidTimens) {
      if (!Ns::administers(time)) return kerr_t<int64_t>(KError::Perm);
    } else {
      std::string_view text(tmp, len);
      auto st = wk == NodeKind::PidSetgroups
                    ? user->write_setgroups(text)
                    : user->write_map(wk == NodeKind::PidGidMap, text);
      if (!st) return kerr_t<int64_t>(st.error());
    }
    return static_cast<int64_t>(len);
  }
  if (kind_of(id) == NodeKind::Sysctl) {
    if (len == 0) {
      return int64_t{0};
    }
    if (len > k_sysctl_write_max) {
      return kerr_t<int64_t>(KError::Inval);
    }
    char tmp[k_sysctl_write_max];
    if (!UAccess::copyin(tmp, user_buf, len)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    if (auto st = apply_sysctl(id, tmp, len); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return static_cast<int64_t>(len);
  }
  if (kind_of(id) != NodeKind::Kprof && kind_of(id) != NodeKind::Kstat &&
      kind_of(id) != NodeKind::Perf) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0) {
    return int64_t{0};
  }
  char tmp[128];
  size_t n = len < sizeof(tmp) ? len : sizeof(tmp);
  if (!UAccess::copyin(tmp, user_buf, n)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  if (kind_of(id) == NodeKind::Perf) {
    if (!Perf::command(tmp, n)) {
      return kerr_t<int64_t>(KError::Inval);
    }
    return static_cast<int64_t>(len);
  }
  if (!kprof_cmd_is_reset(tmp, n)) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (kind_of(id) == NodeKind::Kstat) {
    KStat::reset();
  } else {
    KProf::reset();
  }
  return static_cast<int64_t>(len);
}

KResult<size_t> ProcFs::write_kernel(FsNodeId id, size_t, const void* kbuf,
                                     size_t len) {
  if (kind_of(id) == NodeKind::Sysctl) {
    if (len == 0) {
      return size_t{0};
    }
    if (kbuf == nullptr) {
      return kerr_t<size_t>(KError::Inval);
    }
    if (auto st = apply_sysctl(id, static_cast<const char*>(kbuf), len); !st) {
      return kerr_t<size_t>(st.error());
    }
    return len;
  }
  if (kind_of(id) != NodeKind::Kprof && kind_of(id) != NodeKind::Kstat &&
      kind_of(id) != NodeKind::Perf) {
    return kerr_t<size_t>(KError::Inval);
  }
  if (len == 0) {
    return size_t{0};
  }
  if (kbuf == nullptr) {
    return kerr_t<size_t>(KError::Inval);
  }
  if (kind_of(id) == NodeKind::Perf) {
    if (!Perf::command(static_cast<const char*>(kbuf), len)) {
      return kerr_t<size_t>(KError::Inval);
    }
    return len;
  }
  if (!kprof_cmd_is_reset(static_cast<const char*>(kbuf), len)) {
    return kerr_t<size_t>(KError::Inval);
  }
  if (kind_of(id) == NodeKind::Kstat) {
    KStat::reset();
    return len;
  }
  KProf::reset();
  return len;
}

KResult<int64_t> ProcFs::readdir(FsNodeId dir, size_t* offset,
                                 DaveGuestDirEntry* entry) const {
  if (offset == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  NodeKind k = kind_of(dir);

  if (k == NodeKind::Root) {
    constexpr size_t k_nfiles =
        sizeof(k_root_nodes) / sizeof(k_root_nodes[0]);
    if (*offset < k_nfiles) {
      const NamedNode& ent = k_root_nodes[*offset];
      (*offset)++;
      if (auto st = emit_dirent(entry, ent.dtype, ent.name); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    size_t idx = *offset - k_nfiles;
    for (uint32_t pid = 1; pid <= Process::pid_slots(); pid++) {
      Process* p = Process::find(pid);
      if (p == nullptr || !Ns::visible_in_current_pidns(p)) {
        continue;
      }
      if (idx == 0) {
        (*offset)++;
        char name[16];
        u32_to_dec(Ns::visible_pid(p), name, sizeof(name));
        if (auto st = emit_dirent(entry, VFS_DT_DIR, name); !st) {
          return kerr_t<int64_t>(st.error());
        }
        return int64_t{1};
      }
      idx--;
    }
    if (Ns::current_pid() && Ns::current_pid()->level()) return int64_t{0};
    for (size_t tid = 0; tid < scheduler.slot_count(); tid++) {
      Thread* t = scheduler.thread_slot(tid);
      if (!scheduler.is_kernel_thread(t)) {
        continue;
      }
      if (idx == 0) {
        (*offset)++;
        char name[16];
        u32_to_dec(kthread_virtual_pid(t->id), name, sizeof(name));
        if (auto st = emit_dirent(entry, VFS_DT_DIR, name); !st) {
          return kerr_t<int64_t>(st.error());
        }
        return int64_t{1};
      }
      idx--;
    }
    return int64_t{0};
  }

  if (k == NodeKind::PidDir) {
    uint32_t pid = pid_of(dir);
    if (!pid_dir_exists(pid)) {
      return kerr_t<int64_t>(KError::NotFound);
    }
    const bool is_proc = Process::find(pid) != nullptr;
    /* Processes: status, comm, stat, cwd, fd, task.
     * Kernel threads: status, comm, stat. */
    const size_t nents = is_proc ? k_pid_node_count : k_kthread_pid_ents;
    while (*offset < nents &&
           !pid_entry_visible(pid, k_pid_nodes[*offset].kind)) {
      (*offset)++;
    }
    if (*offset >= nents) {
      return int64_t{0};
    }
    size_t i = (*offset)++;
    if (auto st = emit_dirent(entry, k_pid_nodes[i].dtype,
                              k_pid_nodes[i].name);
        !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{1};
  }

  if (k == NodeKind::PidNsDir) {
    if (Process::find(pid_of(dir)) == nullptr) {
      return kerr_t<int64_t>(KError::NotFound);
    }
    constexpr size_t nents = sizeof(k_ns_nodes) / sizeof(k_ns_nodes[0]);
    if (*offset >= nents) {
      return int64_t{0};
    }
    size_t i = (*offset)++;
    if (auto st = emit_dirent(entry, k_ns_nodes[i].dtype, k_ns_nodes[i].name);
        !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{1};
  }

  if (is_fd_dir(dir)) {
    Process* p = Process::find(pid_of(dir));
    if (p == nullptr) {
      return kerr_t<int64_t>(KError::NotFound);
    }
    if (k == NodeKind::PidFdInfoDir && p != Process::current)
      return kerr_t<int64_t>(KError::Acces);
    // Use the descriptor number, not the ordinal among currently open
    // files. A child closing inherited fds during readdir must see each one.
    for (size_t fd = *offset; fd < p->fds.nofile(); fd++) {
      if (p->fds.file(static_cast<int>(fd)) == nullptr) {
        continue;
      }
      char name[16];
      u32_to_dec(static_cast<uint32_t>(fd), name, sizeof(name));
      uint32_t type = k == NodeKind::PidFdDir ? VFS_DT_LNK : VFS_DT_REG;
      if (auto st = emit_dirent(entry, type, name); !st) {
        return kerr_t<int64_t>(st.error());
      }
      *offset = fd + 1;
      return int64_t{1};
    }
    return int64_t{0};
  }

  if (k == NodeKind::TaskDir) {
    Process* p = Process::find(pid_of(dir));
    if (p == nullptr) {
      return kerr_t<int64_t>(KError::NotFound);
    }
    size_t seen = 0;
    for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
      if (t->state == THREAD_UNUSED) {
        continue;
      }
      if (seen == *offset) {
        (*offset)++;
        char name[16];
        u32_to_dec(visible_tid(t), name, sizeof(name));
        if (auto st = emit_dirent(entry, VFS_DT_DIR, name); !st) {
          return kerr_t<int64_t>(st.error());
        }
        return int64_t{1};
      }
      seen++;
    }
    return int64_t{0};
  }

  if (k == NodeKind::TaskTidDir) {
    if (find_user_thread_sched(pid_of(dir)) == nullptr) {
      return kerr_t<int64_t>(KError::NotFound);
    }
    static const char* const k_ents[] = {"status", "comm", "stat"};
    static const uint32_t k_types[] = {VFS_DT_REG, VFS_DT_REG, VFS_DT_REG};
    if (*offset >= 3) {
      return int64_t{0};
    }
    size_t i = (*offset)++;
    if (auto st = emit_dirent(entry, k_types[i], k_ents[i]); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{1};
  }

  if (k == NodeKind::SysDir) {
    static const char* const k_ents[] = {"kernel", "fs"};
    if (*offset >= 2) {
      return int64_t{0};
    }
    size_t i = (*offset)++;
    if (auto st = emit_dirent(entry, VFS_DT_DIR, k_ents[i]); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{1};
  }

  if (k == NodeKind::SysFsDir) {
    if (*offset == 0) {
      (*offset)++;
      if (auto st = emit_dirent(entry, VFS_DT_DIR, "inotify"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    if (*offset == 1) {
      (*offset)++;
      if (auto st = emit_dirent(entry, VFS_DT_REG, "nr_open"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    return int64_t{0};
  }

  if (k == NodeKind::SysFsInotifyDir) {
    constexpr size_t nents = sizeof(k_sys_inotify) / sizeof(k_sys_inotify[0]);
    if (*offset >= nents) {
      return int64_t{0};
    }
    const SysctlNode& ent = k_sys_inotify[(*offset)++];
    if (auto st = emit_dirent(entry, VFS_DT_REG, ent.name); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{1};
  }

  if (k == NodeKind::SysvipcDir) {
    static const char* const k_ents[] = {"msg", "sem", "shm"};
    if (*offset >= 3) {
      return int64_t{0};
    }
    size_t i = (*offset)++;
    if (auto st = emit_dirent(entry, VFS_DT_REG, k_ents[i]); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{1};
  }

  if (k == NodeKind::SysKernelDir) {
    constexpr size_t nents = sizeof(k_sys_kernel) / sizeof(k_sys_kernel[0]);
    if (*offset >= nents) {
      return int64_t{0};
    }
    const SysctlNode& ent = k_sys_kernel[(*offset)++];
    if (auto st = emit_dirent(entry, VFS_DT_REG, ent.name); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{1};
  }

  if (k == NodeKind::SubspaceDir) {
    std::vector<SubspaceDirEnt> names = subspace_dir_names();
    if (*offset >= names.size()) {
      return int64_t{0};
    }
    const SubspaceDirEnt& ent = names[(*offset)++];
    if (auto st = emit_dirent(entry, VFS_DT_REG, ent.name.c_str()); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{1};
  }

  return kerr_t<int64_t>(KError::Inval);
}

void ProcFs::self_check() {
  auto show = [this](FsNodeId id, const char* what, const char* needle) {
    char buf[2048]; /* /proc/stat includes up to 32 per-CPU lines. */
    auto n = read_kernel(id, 0, buf, sizeof(buf) - 1);
    if (!n || *n == 0) {
      printf("procfs FAIL: %s empty\n", what);
      for (;;) {
      }
    }
    size_t len = *n;
    if (len >= sizeof(buf)) {
      len = sizeof(buf) - 1;
    }
    buf[len] = '\0';
    if (needle != nullptr && strstr(buf, needle) == nullptr) {
      printf("procfs FAIL: %s missing \"%s\"\n%s\n", what, needle, buf);
      for (;;) {
      }
    }
    printf("procfs %s: %s", what, buf);
  };

  show(make_id(NodeKind::Uptime), "uptime", ".");
  show(make_id(NodeKind::Loadavg), "loadavg", "/");
  show(make_id(NodeKind::Version), "version", "Proxima Centauri");
  show(make_id(NodeKind::Stat), "stat", "procs_running");
  show(make_id(NodeKind::Kstat), "kstat", "ctxt");
  show(make_id(NodeKind::Mounts), "mounts", " / ");
  show(make_id(NodeKind::Filesystems), "filesystems", "proc");
  show(make_id(NodeKind::Cmdline), "cmdline", nullptr);

  bool saw_thread = false;
  for (size_t tid = 0; tid < scheduler.slot_count(); tid++) {
    Thread* t = scheduler.thread_slot(tid);
    if (!scheduler.is_kernel_thread(t)) {
      continue;
    }
    show(make_id(NodeKind::PidStat, kthread_virtual_pid(t->id)), "kthread",
         "(");
    saw_thread = true;
    break;
  }
  if (!saw_thread) {
    printf("procfs FAIL: no kernel thread\n");
    for (;;) {
    }
  }
  CpuTimes ct{};
  scheduler.read_cpu(&ct);
  if (scheduler.ticks > 0 &&
      (ct.user + ct.system + ct.idle == 0 || ct.ctxt == 0)) {
    printf("procfs FAIL: cpu ticks user %llu sys %llu idle %llu ctxt %llu\n",
           static_cast<unsigned long long>(ct.user),
           static_cast<unsigned long long>(ct.system),
           static_cast<unsigned long long>(ct.idle),
           static_cast<unsigned long long>(ct.ctxt));
    for (;;) {
    }
  }
  if (!scheduler.load_decay_sane()) {
    printf("procfs FAIL: loadavg decay\n");
    for (;;) {
    }
  }
  printf("procfs cpu: user %llu system %llu idle %llu ctxt %llu\n",
         static_cast<unsigned long long>(ct.user),
         static_cast<unsigned long long>(ct.system),
         static_cast<unsigned long long>(ct.idle),
         static_cast<unsigned long long>(ct.ctxt));
  printf("procfs loadavg decay ok\n");

  auto sys = lookup_at(root_id(), "sys");
  auto kern = sys ? lookup_at(*sys, "kernel") : kerr_t<FsNodeId>(KError::NotFound);
  auto host = kern ? lookup_at(*kern, "hostname")
                   : kerr_t<FsNodeId>(KError::NotFound);
  auto up = host ? lookup_at(*host, "..") : kerr_t<FsNodeId>(KError::NotFound);
  if (!sys || !kern || !host || !up || *up != *kern ||
      kind_of(*kern) != NodeKind::SysKernelDir ||
      pid_of(*host) != static_cast<uint32_t>(SysctlId::Hostname)) {
    printf("procfs FAIL: sys lookup\n");
    for (;;) {
    }
  }

  auto sys_id = [](SysctlId id) {
    return make_id(NodeKind::Sysctl, static_cast<uint32_t>(id));
  };
  show(sys_id(SysctlId::Ostype), "sys/kernel/ostype", "DaveOS");
  show(sys_id(SysctlId::Osrelease), "sys/kernel/osrelease", "Proxima Centauri");
  show(sys_id(SysctlId::Version), "sys/kernel/version", "#1");
  show(sys_id(SysctlId::Hostname), "sys/kernel/hostname", "daveos");
  show(sys_id(SysctlId::Domainname), "sys/kernel/domainname", "(none)");
  char num[32];
  u32_to_dec(static_cast<uint32_t>(Process::pid_max()), num, sizeof(num));
  show(sys_id(SysctlId::PidMax), "sys/kernel/pid_max", num);
  u32_to_dec(static_cast<uint32_t>(FdTable::nr_open()), num, sizeof(num));
  show(sys_id(SysctlId::NrOpen), "sys/fs/nr_open", num);
  show(sys_id(SysctlId::InotifyMaxUserWatches),
       "sys/fs/inotify/max_user_watches", "65536");
  u32_to_dec(static_cast<uint32_t>(scheduler.threads_max()), num, sizeof(num));
  show(sys_id(SysctlId::ThreadsMax), "sys/kernel/threads-max", num);
  show(sys_id(SysctlId::Printk), "sys/kernel/printk", "1");
  show(sys_id(SysctlId::SubspaceSlots), "sys/kernel/subspace_slots", "64");
  show(sys_id(SysctlId::SubspaceSlotSize), "sys/kernel/subspace_slot_size",
       "4096");
  auto subspace = lookup_at(root_id(), "subspace");
  auto subspace_up =
      subspace ? lookup_at(*subspace, "..") : kerr_t<FsNodeId>(KError::NotFound);
  if (!subspace || !subspace_up || *subspace_up != root_id() ||
      kind_of(*subspace) != NodeKind::SubspaceDir) {
    printf("procfs FAIL: subspace lookup\n");
    for (;;) {
    }
  }
  if (inode_mode(sys_id(SysctlId::Ostype)) != (VFS_S_IFREG | 0444) ||
      inode_mode(sys_id(SysctlId::Hostname)) != (VFS_S_IFREG | 0644) ||
      inode_mode(sys_id(SysctlId::Printk)) != (VFS_S_IFREG | 0644) ||
      inode_mode(make_id(NodeKind::SysKernelDir)) != (VFS_S_IFDIR | 0555)) {
    printf("procfs FAIL: sysctl mode\n");
    for (;;) {
    }
  }
  const char neu[] = "smokehost\n";
  auto wrote = write_kernel(sys_id(SysctlId::Hostname), 0, neu, sizeof(neu) - 1);
  if (!wrote || *wrote != sizeof(neu) - 1 ||
      strcmp(Uts::nodename(), "smokehost") != 0) {
    printf("procfs FAIL: hostname write\n");
    for (;;) {
    }
  }
  show(sys_id(SysctlId::Hostname), "sys/kernel/hostname", "smokehost");
  const char back[] = "daveos\n";
  wrote = write_kernel(sys_id(SysctlId::Hostname), 0, back, sizeof(back) - 1);
  if (!wrote || strcmp(Uts::nodename(), "daveos") != 0) {
    printf("procfs FAIL: hostname restore\n");
    for (;;) {
    }
  }
  char line[40];
  int ln = snprintf(line, sizeof(line), "%s\n", num);
  if (ln < 0 ||
      !write_kernel(sys_id(SysctlId::ThreadsMax), 0, line,
                    static_cast<size_t>(ln))) {
    printf("procfs FAIL: threads-max write\n");
    for (;;) {
    }
  }
  if (write_kernel(sys_id(SysctlId::PidMax), 0, "0\n", 2) ||
      write_kernel(sys_id(SysctlId::Ostype), 0, "Nope\n", 5)) {
    printf("procfs FAIL: sysctl rejected a bad write\n");
    for (;;) {
    }
  }
  printf("procfs sysctl ok\n");
  const char printk_off[] = "0\n";
  auto pk = write_kernel(sys_id(SysctlId::Printk), 0, printk_off,
                          sizeof(printk_off) - 1);
  if (!pk || *pk != sizeof(printk_off) - 1 || klog.console()) {
    klog.set_console(true);
    printf("procfs FAIL: printk off\n");
    for (;;) {
    }
  }
  const char printk_on[] = "1\n";
  pk = write_kernel(sys_id(SysctlId::Printk), 0, printk_on,
                    sizeof(printk_on) - 1);
  if (!pk || *pk != sizeof(printk_on) - 1 || !klog.console()) {
    klog.set_console(true);
    printf("procfs FAIL: printk on\n");
    for (;;) {
    }
  }
  printf("procfs ok\n");
}

void ProcFs::check_process(const Process* p) const {
  if (p == nullptr) {
    printf("procfs FAIL: no process\n");
    for (;;) {
    }
  }
  char buf[k_proc_text];
  size_t n = format_blob(p->cmdline_, buf, sizeof(buf));
  if (n < 6 || memcmp(buf, "hello", 5) != 0 || buf[5] != '\0') {
    printf("procfs FAIL: cmdline\n");
    for (;;) {
    }
  }
  printf("procfs pid cmdline: hello\n");
  n = format_maps(p, buf, sizeof(buf));
  if (n == 0 || strstr(buf, "r-xp") == nullptr ||
      strstr(buf, "[stack]") == nullptr ||
      strstr(buf, "0000ffffff800000-0001000000000000") == nullptr) {
    printf("procfs FAIL: maps\n%s\n", buf);
    for (;;) {
    }
  }
  CpuTimes ct{};
  scheduler.read_cpu(&ct);
  if (ct.user == 0) {
    printf("procfs FAIL: no user ticks\n");
    for (;;) {
    }
  }
  if (inode_mode(make_id(NodeKind::PidEnviron, p->id)) == 0) {
    printf("procfs FAIL: environ missing\n");
    for (;;) {
    }
  }
  printf("procfs pid maps:\n%s", buf);
  printf("procfs pid ok\n");
}

void ProcFs::check_exec(const Process* p) const {
  static bool once = false;
  const char* mode = Cmdline::value("daveos.mode");
  if (once || p == nullptr || mode == nullptr || strcmp(mode, "smoke") != 0) {
    return;
  }
  once = true;
  if (p->exe_path_.empty() || p->exe_path_[0] != '/') {
    printf("procfs FAIL: exe \"%s\"\n", p->exe_path_.c_str());
    for (;;) {
    }
  }
  char buf[k_proc_text];
  size_t n = format_maps(p, buf, sizeof(buf));
  if (n == 0 || strstr(buf, "r-xp") == nullptr ||
      strstr(buf, p->exe_path_.c_str()) == nullptr ||
      strstr(buf, "[stack]") == nullptr ||
      strstr(buf, "0000ffffff800000-0001000000000000") == nullptr) {
    printf("procfs FAIL: exec maps\nexe %s\n%s\n", p->exe_path_.c_str(), buf);
    for (;;) {
    }
  }
  printf("procfs exe: %s\n", p->exe_path_.c_str());
  printf("procfs exec maps ok\n");
}

bool ProcFs::is_ns_file(FsNodeId id) const { return is_ns_kind(kind_of(id)); }

KRefPtr<Namespace> ProcFs::ns_file(FsNodeId id) const {
  if (!is_ns_file(id)) {
    return {};
  }
  return Ns::namespace_of(Process::find(pid_of(id)),
                          ns_type_of_kind(kind_of(id)));
}
