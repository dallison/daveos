#include "procfs.h"

#include "file.h"
#include "kprof.h"
#include "module.h"
#include "pmm.h"
#include "process.h"
#include "thread.h"
#include "timer.h"
#include "uaccess.h"
#include "vfs.h"

#include <stdio.h>
#include <string.h>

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
  Kprof = 15,         /* /proc/kprof — kernel profile counters */
};

/*
 * Node id packing (FsNodeId is uint32_t):
 *   bits  0..7  kind
 *   bits  8..23 pid (process id, k_kthread_pid_base + sched_id, or
 *                   scheduler thread id for TaskTid*)
 *   bits 24..31 fd
 */
constexpr uint32_t k_kind_mask = 0xffu;
constexpr uint32_t k_pid_shift = 8;
constexpr uint32_t k_pid_mask = 0xffffu;
constexpr uint32_t k_fd_shift = 24;
constexpr uint32_t k_fd_mask = 0xffu;

/* Virtual /proc pids for kernel threads; above Process::pid_max() / PROC_CAP. */
constexpr uint32_t k_kthread_pid_base = 10000u;

FsNodeId make_id(NodeKind kind, uint32_t pid = 0, uint32_t fd = 0) {
  return static_cast<FsNodeId>(static_cast<uint32_t>(kind) |
                               ((pid & k_pid_mask) << k_pid_shift) |
                               ((fd & k_fd_mask) << k_fd_shift));
}

NodeKind kind_of(FsNodeId id) {
  return static_cast<NodeKind>(id & k_kind_mask);
}

uint32_t pid_of(FsNodeId id) { return (id >> k_pid_shift) & k_pid_mask; }

uint32_t fd_of(FsNodeId id) { return (id >> k_fd_shift) & k_fd_mask; }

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

[[nodiscard]] uint32_t kthread_virtual_pid(uint16_t tid) {
  return k_kthread_pid_base + static_cast<uint32_t>(tid);
}

[[nodiscard]] Thread* find_kthread(uint32_t pid) {
  if (!is_kthread_pid(pid)) {
    return nullptr;
  }
  uint16_t tid = static_cast<uint16_t>(pid - k_kthread_pid_base);
  Thread* t = scheduler.thread_slot(tid);
  if (!scheduler.is_kernel_thread(t)) {
    return nullptr;
  }
  return t;
}

[[nodiscard]] bool pid_dir_exists(uint32_t pid) {
  return Process::find(pid) != nullptr || find_kthread(pid) != nullptr;
}

/* User thread by scheduler slot id (stored in TaskTid* node ids). */
[[nodiscard]] Thread* find_user_thread_sched(uint32_t sched_id) {
  if (sched_id >= THREAD_CAP) {
    return nullptr;
  }
  Thread* t = scheduler.thread_slot(sched_id);
  if (t == nullptr || t->state == THREAD_UNUSED || t->proc == nullptr) {
    return nullptr;
  }
  return t;
}

[[nodiscard]] Thread* find_live_proc_thread(Process* p, uint32_t local_tid) {
  if (p == nullptr || local_tid == 0) {
    return nullptr;
  }
  for (Thread* t = p->threads; t != nullptr; t = t->proc_next) {
    if (t->tid == local_tid && t->state != THREAD_UNUSED) {
      return t;
    }
  }
  return nullptr;
}

size_t format_meminfo(char* buf, size_t buflen) {
  uint64_t total_kb =
      (static_cast<uint64_t>(pmm.total_count()) * PAGE_SIZE) / 1024u;
  uint64_t free_kb =
      (static_cast<uint64_t>(pmm.free_count()) * PAGE_SIZE) / 1024u;
  int n = snprintf(buf, buflen,
                   "MemTotal:       %llu kB\n"
                   "MemFree:        %llu kB\n"
                   "MemAvailable:   %llu kB\n",
                   static_cast<unsigned long long>(total_kb),
                   static_cast<unsigned long long>(free_kb),
                   static_cast<unsigned long long>(free_kb));
  if (n < 0) {
    return 0;
  }
  if (static_cast<size_t>(n) >= buflen) {
    return buflen > 0 ? buflen - 1 : 0;
  }
  return static_cast<size_t>(n);
}

size_t format_cpuinfo(char* buf, size_t buflen) {
  int n = snprintf(buf, buflen,
                   "processor\t: 0\n"
                   "model name\t: DaveOS aarch64\n"
                   "BogoMIPS\t: 100.00\n"
                   "Features\t: fp asimd\n"
                   "CPU implementer\t: 0x41\n"
                   "CPU architecture: 8\n"
                   "CPU variant\t: 0x0\n"
                   "CPU part\t: 0xd08\n"
                   "CPU revision\t: 0\n");
  if (n < 0) {
    return 0;
  }
  if (static_cast<size_t>(n) >= buflen) {
    return buflen > 0 ? buflen - 1 : 0;
  }
  return static_cast<size_t>(n);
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

size_t format_status(Process* p, char* buf, size_t buflen) {
  if (p == nullptr) {
    return 0;
  }
  uint32_t ppid = p->parent != nullptr ? p->parent->id : 0;
  int n = snprintf(buf, buflen,
                   "Name:\t%s\n"
                   "State:\t%c\n"
                   "Tgid:\t%u\n"
                   "Pid:\t%u\n"
                   "PPid:\t%u\n"
                   "Uid:\t%u\t%u\t%u\t%u\n"
                   "Gid:\t%u\t%u\t%u\t%u\n"
                   "Threads:\t%u\n",
                   p->name[0] != '\0' ? p->name : "?", state_char(p->state),
                   p->id, p->id, ppid, p->uid(), p->euid(), p->suid(),
                   p->euid(), p->gid(), p->egid(), p->sgid(), p->egid(),
                   p->live_threads);
  if (n < 0) {
    return 0;
  }
  if (static_cast<size_t>(n) >= buflen) {
    return buflen > 0 ? buflen - 1 : 0;
  }
  return static_cast<size_t>(n);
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
                   "Threads:\t1\n",
                   name, thread_state_char(t->state), pid, pid);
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

/* /proc/PID/task/TID/status — Pid is process-local tid; Tgid is the process. */
size_t format_task_status(Thread* t, char* buf, size_t buflen) {
  if (t == nullptr || t->proc == nullptr) {
    return 0;
  }
  Process* p = t->proc;
  uint32_t ppid = p->parent != nullptr ? p->parent->id : 0;
  const char* name = p->name[0] != '\0' ? p->name : "?";
  int n = snprintf(buf, buflen,
                   "Name:\t%s\n"
                   "State:\t%c\n"
                   "Tgid:\t%u\n"
                   "Pid:\t%u\n"
                   "PPid:\t%u\n"
                   "Uid:\t%u\t%u\t%u\t%u\n"
                   "Gid:\t%u\t%u\t%u\t%u\n"
                   "Threads:\t1\n",
                   name, thread_state_char(t->state), p->id, t->tid, ppid,
                   p->uid(), p->euid(), p->suid(), p->euid(), p->gid(),
                   p->egid(), p->sgid(), p->egid());
  if (n < 0) {
    return 0;
  }
  if (static_cast<size_t>(n) >= buflen) {
    return buflen > 0 ? buflen - 1 : 0;
  }
  return static_cast<size_t>(n);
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
  return u32_to_dec(cur->id, buf, buflen);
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

size_t format_node(FsNodeId id, char* buf, size_t buflen) {
  switch (kind_of(id)) {
    case NodeKind::Meminfo:
      return format_meminfo(buf, buflen);
    case NodeKind::Cpuinfo:
      return format_cpuinfo(buf, buflen);
    case NodeKind::Modules:
      return format_modules(buf, buflen);
    case NodeKind::Kprof:
      return KProf::format(buf, buflen);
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
    case NodeKind::PidFd:
      return format_fd_target(Process::find(pid_of(id)),
                              static_cast<int>(fd_of(id)), buf, buflen);
    case NodeKind::TaskTidStatus:
      return format_task_status(find_user_thread_sched(pid_of(id)), buf,
                                buflen);
    case NodeKind::TaskTidComm:
      return format_task_comm(find_user_thread_sched(pid_of(id)), buf, buflen);
    default:
      return 0;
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

bool node_exists(FsNodeId id) {
  switch (kind_of(id)) {
    case NodeKind::Root:
    case NodeKind::Meminfo:
    case NodeKind::Cpuinfo:
    case NodeKind::Modules:
    case NodeKind::Kprof:
    case NodeKind::Self:
      return true;
    case NodeKind::PidDir:
    case NodeKind::PidStatus:
    case NodeKind::PidComm:
      return pid_dir_exists(pid_of(id));
    case NodeKind::PidFdDir:
    case NodeKind::TaskDir:
      return Process::find(pid_of(id)) != nullptr;
    case NodeKind::PidFd: {
      Process* p = Process::find(pid_of(id));
      if (p == nullptr) {
        return false;
      }
      return p->fds.file(static_cast<int>(fd_of(id))) != nullptr;
    }
    case NodeKind::TaskTidDir:
    case NodeKind::TaskTidStatus:
    case NodeKind::TaskTidComm:
      return find_user_thread_sched(pid_of(id)) != nullptr;
    default:
      return false;
  }
}

}  // namespace

ProcFs procfs;

FsNodeId ProcFs::root_id() const { return make_id(NodeKind::Root); }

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
      case NodeKind::TaskDir:
        return make_id(NodeKind::PidDir, pid_of(dir));
      case NodeKind::TaskTidDir: {
        Thread* t = find_user_thread_sched(pid_of(dir));
        if (t == nullptr || t->proc == nullptr) {
          return kerr_t<FsNodeId>(KError::NotFound);
        }
        return make_id(NodeKind::TaskDir, t->proc->id);
      }
      case NodeKind::Meminfo:
      case NodeKind::Cpuinfo:
      case NodeKind::Modules:
      case NodeKind::Kprof:
      case NodeKind::Self:
      case NodeKind::PidStatus:
      case NodeKind::PidComm:
      case NodeKind::TaskTidStatus:
      case NodeKind::TaskTidComm:
        return make_id(NodeKind::Root); /* should not lookup .. on files */
      case NodeKind::PidFd:
        return make_id(NodeKind::PidFdDir, pid_of(dir));
      default:
        return kerr_t<FsNodeId>(KError::NotFound);
    }
  }

  if (k == NodeKind::Root) {
    if (name == "meminfo") {
      return make_id(NodeKind::Meminfo);
    }
    if (name == "cpuinfo") {
      return make_id(NodeKind::Cpuinfo);
    }
    if (name == "modules") {
      return make_id(NodeKind::Modules);
    }
    if (name == "kprof") {
      return make_id(NodeKind::Kprof);
    }
    if (name == "self") {
      return make_id(NodeKind::Self);
    }
    uint32_t pid = 0;
    if (parse_u32(name, &pid) && pid_dir_exists(pid)) {
      return make_id(NodeKind::PidDir, pid);
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::PidDir) {
    uint32_t pid = pid_of(dir);
    if (!pid_dir_exists(pid)) {
      return kerr_t<FsNodeId>(KError::NotFound);
    }
    if (name == "status") {
      return make_id(NodeKind::PidStatus, pid);
    }
    if (name == "comm") {
      return make_id(NodeKind::PidComm, pid);
    }
    /* Kernel threads have no fd/task trees. */
    if (Process::find(pid) != nullptr) {
      if (name == "fd") {
        return make_id(NodeKind::PidFdDir, pid);
      }
      if (name == "task") {
        return make_id(NodeKind::TaskDir, pid);
      }
    }
    return kerr_t<FsNodeId>(KError::NotFound);
  }

  if (k == NodeKind::PidFdDir) {
    uint32_t pid = pid_of(dir);
    Process* p = Process::find(pid);
    if (p == nullptr) {
      return kerr_t<FsNodeId>(KError::NotFound);
    }
    uint32_t fd = 0;
    if (!parse_u32(name, &fd) || fd >= p->fds.nofile()) {
      return kerr_t<FsNodeId>(KError::NotFound);
    }
    if (p->fds.file(static_cast<int>(fd)) == nullptr) {
      return kerr_t<FsNodeId>(KError::NotFound);
    }
    return make_id(NodeKind::PidFd, pid, fd);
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
KStatus ProcFs::truncate(FsNodeId, uint32_t) { return rofs(); }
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
    case NodeKind::TaskDir:
    case NodeKind::TaskTidDir:
      return VFS_S_IFDIR | 0555;
    case NodeKind::Self:
    case NodeKind::PidFd:
      return VFS_S_IFLNK | 0777;
    case NodeKind::Meminfo:
    case NodeKind::Cpuinfo:
    case NodeKind::Modules:
    case NodeKind::PidStatus:
    case NodeKind::PidComm:
    case NodeKind::TaskTidStatus:
    case NodeKind::TaskTidComm:
      return VFS_S_IFREG | 0444;
    case NodeKind::Kprof:
      return VFS_S_IFREG | 0666;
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
  int64_t now = static_cast<int64_t>(timer.realtime_ns());
  out->access_time_ns = now;
  out->modification_time_ns = now;
  out->status_change_time_ns = now;
  if ((mode & VFS_S_IFMT) == VFS_S_IFREG ||
      (mode & VFS_S_IFMT) == VFS_S_IFLNK) {
    char tmp[4096];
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
    if (ck == NodeKind::Meminfo) {
      lit = "meminfo";
    } else if (ck == NodeKind::Cpuinfo) {
      lit = "cpuinfo";
    } else if (ck == NodeKind::Modules) {
      lit = "modules";
    } else if (ck == NodeKind::Kprof) {
      lit = "kprof";
    } else if (ck == NodeKind::Self) {
      lit = "self";
    } else if (ck == NodeKind::PidDir) {
      size_t n = u32_to_dec(pid_of(child), out, out_len);
      return n;
    }
  } else if (dk == NodeKind::PidDir && pid_of(dir) == pid_of(child)) {
    if (ck == NodeKind::PidStatus) {
      lit = "status";
    } else if (ck == NodeKind::PidComm) {
      lit = "comm";
    } else if (ck == NodeKind::PidFdDir) {
      lit = "fd";
    } else if (ck == NodeKind::TaskDir) {
      lit = "task";
    }
  } else if (dk == NodeKind::PidFdDir && ck == NodeKind::PidFd &&
             pid_of(dir) == pid_of(child)) {
    size_t n = u32_to_dec(fd_of(child), out, out_len);
    return n;
  } else if (dk == NodeKind::TaskDir && ck == NodeKind::TaskTidDir) {
    Thread* t = find_user_thread_sched(pid_of(child));
    if (t == nullptr || t->proc == nullptr || t->proc->id != pid_of(dir)) {
      return kerr_t<size_t>(KError::NotFound);
    }
    size_t n = u32_to_dec(t->tid, out, out_len);
    return n;
  } else if (dk == NodeKind::TaskTidDir && pid_of(dir) == pid_of(child)) {
    if (ck == NodeKind::TaskTidStatus) {
      lit = "status";
    } else if (ck == NodeKind::TaskTidComm) {
      lit = "comm";
    }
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

KResult<size_t> ProcFs::read_kernel(FsNodeId id, size_t offset, void* kbuf,
                                    size_t len) const {
  if (kbuf == nullptr) {
    return kerr_t<size_t>(KError::Inval);
  }
  char tmp[4096];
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
  char tmp[4096];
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

KResult<int64_t> ProcFs::write(FsNodeId id, size_t, uintptr_t user_buf,
                               size_t len) {
  if (kind_of(id) != NodeKind::Kprof) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0) {
    return int64_t{0};
  }
  char tmp[64];
  size_t n = len < sizeof(tmp) ? len : sizeof(tmp);
  if (!UAccess::copyin(tmp, user_buf, n)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  if (!kprof_cmd_is_reset(tmp, n)) {
    return kerr_t<int64_t>(KError::Inval);
  }
  KProf::reset();
  return static_cast<int64_t>(len);
}

KResult<size_t> ProcFs::write_kernel(FsNodeId id, size_t, const void* kbuf,
                                     size_t len) {
  if (kind_of(id) != NodeKind::Kprof) {
    return kerr_t<size_t>(KError::Inval);
  }
  if (len == 0) {
    return size_t{0};
  }
  if (kbuf == nullptr ||
      !kprof_cmd_is_reset(static_cast<const char*>(kbuf), len)) {
    return kerr_t<size_t>(KError::Inval);
  }
  KProf::reset();
  return len;
}

KResult<int64_t> ProcFs::readdir(FsNodeId dir, size_t* offset,
                                 uintptr_t entry_uaddr) const {
  if (offset == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  NodeKind k = kind_of(dir);

  if (k == NodeKind::Root) {
    /* 0=meminfo, 1=cpuinfo, 2=modules, 3=kprof, 4=self, then live pids. */
    if (*offset == 0) {
      (*offset)++;
      if (auto st = emit_dirent(entry_uaddr, VFS_DT_REG, "meminfo"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    if (*offset == 1) {
      (*offset)++;
      if (auto st = emit_dirent(entry_uaddr, VFS_DT_REG, "cpuinfo"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    if (*offset == 2) {
      (*offset)++;
      if (auto st = emit_dirent(entry_uaddr, VFS_DT_REG, "modules"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    if (*offset == 3) {
      (*offset)++;
      if (auto st = emit_dirent(entry_uaddr, VFS_DT_REG, "kprof"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    if (*offset == 4) {
      (*offset)++;
      if (auto st = emit_dirent(entry_uaddr, VFS_DT_LNK, "self"); !st) {
        return kerr_t<int64_t>(st.error());
      }
      return int64_t{1};
    }
    size_t idx = *offset - 5;
    for (uint32_t pid = 1; pid <= Process::pid_max(); pid++) {
      if (Process::find(pid) == nullptr) {
        continue;
      }
      if (idx == 0) {
        (*offset)++;
        char name[16];
        u32_to_dec(pid, name, sizeof(name));
        if (auto st = emit_dirent(entry_uaddr, VFS_DT_DIR, name); !st) {
          return kerr_t<int64_t>(st.error());
        }
        return int64_t{1};
      }
      idx--;
    }
    for (size_t tid = 0; tid < scheduler.threads_max(); tid++) {
      Thread* t = scheduler.thread_slot(tid);
      if (!scheduler.is_kernel_thread(t)) {
        continue;
      }
      if (idx == 0) {
        (*offset)++;
        char name[16];
        u32_to_dec(kthread_virtual_pid(t->id), name, sizeof(name));
        if (auto st = emit_dirent(entry_uaddr, VFS_DT_DIR, name); !st) {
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
    /* Processes: status, comm, fd, task. Kernel threads: status, comm. */
    const size_t nents = is_proc ? 4u : 2u;
    static const char* const k_ents[] = {"status", "comm", "fd", "task"};
    static const uint32_t k_types[] = {VFS_DT_REG, VFS_DT_REG, VFS_DT_DIR,
                                       VFS_DT_DIR};
    if (*offset >= nents) {
      return int64_t{0};
    }
    size_t i = (*offset)++;
    if (auto st = emit_dirent(entry_uaddr, k_types[i], k_ents[i]); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{1};
  }

  if (k == NodeKind::PidFdDir) {
    Process* p = Process::find(pid_of(dir));
    if (p == nullptr) {
      return kerr_t<int64_t>(KError::NotFound);
    }
    size_t seen = 0;
    for (size_t fd = 0; fd < p->fds.nofile(); fd++) {
      if (p->fds.file(static_cast<int>(fd)) == nullptr) {
        continue;
      }
      if (seen == *offset) {
        (*offset)++;
        char name[16];
        u32_to_dec(static_cast<uint32_t>(fd), name, sizeof(name));
        if (auto st = emit_dirent(entry_uaddr, VFS_DT_LNK, name); !st) {
          return kerr_t<int64_t>(st.error());
        }
        return int64_t{1};
      }
      seen++;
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
        u32_to_dec(t->tid, name, sizeof(name));
        if (auto st = emit_dirent(entry_uaddr, VFS_DT_DIR, name); !st) {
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
    static const char* const k_ents[] = {"status", "comm"};
    static const uint32_t k_types[] = {VFS_DT_REG, VFS_DT_REG};
    if (*offset >= 2) {
      return int64_t{0};
    }
    size_t i = (*offset)++;
    if (auto st = emit_dirent(entry_uaddr, k_types[i], k_ents[i]); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{1};
  }

  return kerr_t<int64_t>(KError::Inval);
}
