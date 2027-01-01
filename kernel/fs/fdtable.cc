#include "fdtable.h"
#if DAVEOS_CONFIG_SERVICES
#include "dev/service_net.h"
#endif

#include "daveos_syscalls.h"
#include "dev_registry.h"
#include "epoll.h"
#include "fifo.h"
#include "eventfd.h"
#include "file.h"
#include "filelock.h"
#include "landlock.h"
#include "memfd.h"
#include "irqsave.h"
#include "pipe.h"
#include "pmem.h"
#include "poll.h"
#include "process.h"
#include "sched.h"
#include "thread.h"
#include "inotify.h"
#include "signalfd.h"
#include "timerfd.h"
#include "uaccess.h"
#include "net.h"
#include "netlink.h"
#include "packet.h"
#include "tcp.h"
#include "udp.h"
#include "unixsock.h"
#include "vfs.h"

#include <cstdio>
#include <memory>
#include <new>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

namespace {

constexpr uint32_t k_ms_per_tick = 10;

// Keep path-only handles separate from the I/O vnode, including for device
// nodes and FIFOs. They may be used as *at bases without opening the target.
class PathHandle final : public Device {
 public:
  explicit PathHandle(KRefPtr<Vnode> vn) : node_(std::move(vn)) {}
  Vnode* as_path() override { return node_.get(); }
  uint32_t mode() const override { return node_->mode(); }
  KStatus fill_status(DaveWireStatus* out) const override {
    node_->fill_status(out);
    return kok();
  }
  KResult<int64_t> read(uintptr_t, size_t) override {
    return kerr_t<int64_t>(KError::Badf);
  }
  KResult<int64_t> write(uintptr_t, size_t) override {
    return kerr_t<int64_t>(KError::Badf);
  }
 private:
  KRefPtr<Vnode> node_;
};

bool any_waiter_signaled(const PollWaiter* waiters, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (waiters[i].signaled) {
      return true;
    }
  }
  return false;
}

bool take_kick() {
  IrqSave lock;
  bool kicked = scheduler.current->kicked != 0;
  scheduler.current->kicked = 0;
  if (kicked) {
    scheduler.current->kick_eintr = 1;
  }
  return kicked;
}

bool poll_interrupted() {
  return (scheduler.current->uflags & THREAD_UF_EXIT_REQ) != 0 ||
         Process::has_actionable_signal();
}

void drop_poll_pins(File** pinned, PollWaiter* waiters, unsigned count) {
  for (unsigned i = 0; i < count; ++i) {
    if (pinned[i]) {
      pinned[i]->poll_unsubscribe(waiters[i]);
      pinned[i]->put_poll_pin();
    }
  }
  delete[] pinned;
}

void poll_park(PollWaiter* waiters, size_t nwaiters, uint32_t deadline,
               bool wait_forever) {
  IrqSave lock;
  uint32_t now = scheduler.ticks;
  if ((!wait_forever && now >= deadline) || any_waiter_signaled(waiters, nwaiters) ||
      scheduler.current->kicked != 0 || poll_interrupted()) {
    return;
  }
  Thread* self = scheduler.current;
  self->uflags |= THREAD_UF_POLL_WAIT;
  if (wait_forever) {
    self->state = THREAD_WAITING;
  } else {
    scheduler.sleep_current(deadline - now);
  }
  thread_block();
  self->uflags &= static_cast<uint8_t>(~THREAD_UF_POLL_WAIT);
}

}  // namespace

namespace {
constexpr int kF_GETFD = 1;
constexpr int kF_SETFD = 2;
constexpr int kFD_CLOEXEC = 1;
constexpr int kF_DUPFD = 0;
constexpr int kF_GETFL = 3;
constexpr int kF_SETFL = 4;
constexpr int kF_DUPFD_CLOEXEC = 1030;
constexpr int kF_SETOWN = 8;
constexpr int kF_GETOWN = 9;
constexpr int kF_SETSIG = 10;
constexpr int kF_GETSIG = 11;
constexpr int kFallocKeepSize = 1;
/* SOCK_NONBLOCK and O_NONBLOCK share a value; O_CLOEXEC is 02000000. */
constexpr int kOPEN_NONBLOCK = VFS_O_NONBLOCK;
constexpr int kOPEN_CLOEXEC = 02000000;
constexpr int kSOCK_TYPE_MASK = 0xf;

/* Linux struct statx (aarch64 generic layout, 256 bytes). */
struct LinuxStatxTs {
  int64_t tv_sec;
  uint32_t tv_nsec;
  int32_t reserved;
};

struct LinuxStatx {
  uint32_t stx_mask;
  uint32_t stx_blksize;
  uint64_t stx_attributes;
  uint32_t stx_nlink;
  uint32_t stx_uid;
  uint32_t stx_gid;
  uint16_t stx_mode;
  uint16_t spare0;
  uint64_t stx_ino;
  uint64_t stx_size;
  uint64_t stx_blocks;
  uint64_t stx_attributes_mask;
  LinuxStatxTs stx_atime;
  LinuxStatxTs stx_btime;
  LinuxStatxTs stx_ctime;
  LinuxStatxTs stx_mtime;
  uint32_t stx_rdev_major;
  uint32_t stx_rdev_minor;
  uint32_t stx_dev_major;
  uint32_t stx_dev_minor;
  uint64_t stx_mnt_id;
  uint32_t stx_dio_mem_align;
  uint32_t stx_dio_offset_align;
  uint64_t spare3[12];
};
static_assert(sizeof(LinuxStatx) == 256);

/* Linux aarch64 struct stat, 128 bytes. */
struct LinuxStat {
  uint64_t st_dev;
  uint64_t st_ino;
  uint32_t st_mode;
  uint32_t st_nlink;
  uint32_t st_uid;
  uint32_t st_gid;
  uint64_t st_rdev;
  uint64_t pad1;
  int64_t st_size;
  int32_t st_blksize;
  int32_t pad2;
  int64_t st_blocks;
  int64_t atime_sec;
  int64_t atime_nsec;
  int64_t mtime_sec;
  int64_t mtime_nsec;
  int64_t ctime_sec;
  int64_t ctime_nsec;
  int32_t reserved[2];
};
static_assert(sizeof(LinuxStat) == 128);

void fill_linux_stat(LinuxStat* out, const DaveWireStatus& wire) {
  *out = LinuxStat{};
  out->st_dev = wire.device;
  out->st_ino = wire.inode;
  out->st_mode = wire.mode;
  out->st_nlink = static_cast<uint32_t>(wire.hard_link_count);
  out->st_uid = wire.uid;
  out->st_gid = wire.gid;
  out->st_rdev = wire.rdev;
  out->st_size = static_cast<int64_t>(wire.size);
  out->st_blksize = 4096;
  out->st_blocks = static_cast<int64_t>((wire.size + 511) / 512);
  auto split = [](int64_t ns, int64_t* sec, int64_t* nsec) {
    *sec = ns / 1000000000;
    *nsec = ns % 1000000000;
    if (*nsec < 0) {
      *nsec += 1000000000;
      (*sec)--;
    }
  };
  split(wire.access_time_ns, &out->atime_sec, &out->atime_nsec);
  split(wire.modification_time_ns, &out->mtime_sec, &out->mtime_nsec);
  split(wire.status_change_time_ns, &out->ctime_sec, &out->ctime_nsec);
}

/* STATX_BASIC_STATS: every field DaveWireStatus can supply. */
constexpr uint32_t kSTATX_BASIC_STATS = 0x7ffu;

void set_statx_time(LinuxStatxTs* ts, int64_t ns) {
  int64_t sec = ns / 1000000000;
  int64_t rem = ns % 1000000000;
  if (rem < 0) {
    rem += 1000000000;
    sec--;
  }
  ts->tv_sec = sec;
  ts->tv_nsec = static_cast<uint32_t>(rem);
  ts->reserved = 0;
}

KStatus copy_statx(const DaveWireStatus& wire, uintptr_t statx_uaddr) {
  if (statx_uaddr == 0) {
    return kerr(KError::Inval);
  }
  LinuxStatx out{};
  out.stx_mask = kSTATX_BASIC_STATS;
  out.stx_blksize = 4096;
  out.stx_nlink = static_cast<uint32_t>(wire.hard_link_count);
  out.stx_uid = wire.uid;
  out.stx_gid = wire.gid;
  out.stx_mode = static_cast<uint16_t>(wire.mode);
  out.stx_ino = wire.inode;
  out.stx_size = wire.size;
  out.stx_blocks = (wire.size + 511) / 512;
  set_statx_time(&out.stx_atime, wire.access_time_ns);
  set_statx_time(&out.stx_mtime, wire.modification_time_ns);
  set_statx_time(&out.stx_ctime, wire.status_change_time_ns);
  out.stx_dev_major = static_cast<uint32_t>(wire.device >> 32);
  out.stx_dev_minor = static_cast<uint32_t>(wire.device);
  if (!UAccess::copyout(statx_uaddr, &out, sizeof(out))) {
    return kerr(KError::Fault);
  }
  return kok();
}

size_t g_nr_open = DAVEOS_NR_OPEN_DEFAULT;
}  // namespace

size_t FdTable::nr_open() { return g_nr_open; }

KStatus FdTable::set_nr_open(size_t n) {
  if (n == 0 || n > DAVEOS_NR_OPEN_MAX) {
    return kerr(KError::Inval);
  }
  g_nr_open = n;
  return kok();
}

void FdTable::cloexec_ensure(size_t fd) {
  const size_t words = fd / 64u + 1u;
  if (cloexec_.size() < words) {
    cloexec_.resize(words, 0);
  }
}

bool FdTable::cloexec_get(size_t fd) const {
  const size_t word = fd / 64u;
  if (word >= cloexec_.size()) {
    return false;
  }
  return (cloexec_[word] & (uint64_t{1} << (fd % 64u))) != 0;
}

void FdTable::cloexec_set(size_t fd, bool on) {
  cloexec_ensure(fd);
  const uint64_t bit = uint64_t{1} << (fd % 64u);
  if (on) {
    cloexec_[fd / 64u] |= bit;
  } else {
    cloexec_[fd / 64u] &= ~bit;
  }
}

void FdTable::cloexec_clear(size_t fd) { cloexec_set(fd, false); }

void FdTable::clear() {
  fds_.clear();
  cloexec_.clear();
  fs_.reset();
}

KResult<int> FdTable::fcntl(int fd, int cmd, int arg) {
  File* f = get(fd);
  if (f == nullptr) {
    return kerr_t<int>(KError::Badf);
  }
  if (cmd == kF_GETFD) {
    return cloexec_get(static_cast<size_t>(fd)) ? kFD_CLOEXEC : 0;
  }
  if (cmd == kF_SETFD) {
    if ((arg & ~kFD_CLOEXEC) != 0) {
      return kerr_t<int>(KError::Inval);
    }
    cloexec_set(static_cast<size_t>(fd), (arg & kFD_CLOEXEC) != 0);
    return 0;
  }
  if (cmd == kF_GETOWN) {
    return f->owner();
  }
  if (cmd == kF_SETOWN) {
    if (arg > 0 && Process::find(static_cast<uint32_t>(arg)) == nullptr) {
      return kerr_t<int>(KError::Srch);
    }
    f->set_owner(arg);
    return 0;
  }
  if (cmd == kF_GETSIG) {
    return f->owner_sig();
  }
  if (cmd == kF_SETSIG) {
    if (arg < 0 || arg >= 32) {
      return kerr_t<int>(KError::Inval);
    }
    f->set_owner_sig(arg);
    return 0;
  }
  if (cmd == kF_GETFL) {
    return f->status_flags();
  }
  if (cmd == kF_SETFL) {
    f->set_status_flags(arg);
    return 0;
  }
  if (cmd == kF_DUPFD || cmd == kF_DUPFD_CLOEXEC) {
    /* Lowest free descriptor >= arg. The new fd shares the open file. */
    if (arg < 0 || static_cast<size_t>(arg) >= nofile_) {
      return kerr_t<int>(KError::Inval);
    }
    for (size_t n = static_cast<size_t>(arg); n < nofile_; n++) {
      if (get(static_cast<int>(n)) != nullptr) {
        continue;
      }
      if (fds_.size() <= n) {
        fds_.resize(n + 1u);
      }
      fds_[n] = fds_[static_cast<size_t>(fd)];
      cloexec_set(n, cmd == kF_DUPFD_CLOEXEC);
      return static_cast<int>(n);
    }
    return kerr_t<int>(KError::Nomem);
  }
  if (cmd == kFGetSeals || cmd == kFAddSeals) {
    Vnode* vn = f->vnode();
    if (vn == nullptr || !vn->is_memfd()) {
      return kerr_t<int>(KError::Inval);
    }
    if (cmd == kFGetSeals) {
      return static_cast<int>(vn->seals());
    }
    if (auto st = vn->add_seals(static_cast<uint32_t>(arg)); !st) {
      return kerr_t<int>(st.error());
    }
    return 0;
  }
  return kerr_t<int>(KError::Inval);
}

KStatus FdTable::statx_path(std::string_view path, bool follow,
                            uintptr_t statx_uaddr) {
  return statx_at(path, follow, statx_uaddr, cwd());
}

KStatus FdTable::statx_at(std::string_view path, bool follow,
                          uintptr_t statx_uaddr, Vnode* base) {
  if (statx_uaddr == 0) {
    return kerr(KError::Inval);
  }
  DaveWireStatus wire{};
  if (auto st = vfs.status(path, follow, &wire, base); !st) {
    return st;
  }
  return copy_statx(wire, statx_uaddr);
}

KStatus FdTable::statx_fd(int fd, uintptr_t statx_uaddr) {
  auto f = get_ref(fd);
  if (f == nullptr || statx_uaddr == 0) {
    return kerr(KError::Inval);
  }
  DaveWireStatus wire{};
  if (auto st = f->fill_status(&wire); !st) {
    return st;
  }
  return copy_statx(wire, statx_uaddr);
}

void FdTable::close_cloexec() {
  for (size_t i = 0; i < fds_.size(); i++) {
    if (!cloexec_get(i)) {
      continue;
    }
    fds_[i].reset();
    cloexec_clear(i);
  }
}

void FdTable::set_nofile(size_t n) { nofile_ = n; }

int FdTable::alloc_fd() {
  const size_t lim = nofile_;
  for (size_t i = 0; i < fds_.size() && i < lim; i++) {
    if (!fds_[i]) {
      return static_cast<int>(i);
    }
  }
  if (fds_.size() >= lim || fds_.size() >= VFS_MAX_FDS) {
    return -1; /* RLIMIT_NOFILE / nr_open */
  }
  fds_.emplace_back();
  return static_cast<int>(fds_.size() - 1);
}

File* FdTable::get(int fd) const {
  if (fd < 0 || static_cast<size_t>(fd) >= fds_.size()) {
    return nullptr;
  }
  return fds_[static_cast<size_t>(fd)].get();
}

KRefPtr<File> FdTable::get_ref(int fd) const {
  if (fd < 0 || static_cast<size_t>(fd) >= fds_.size()) {
    return {};
  }
  return fds_[static_cast<size_t>(fd)];
}

void FdTable::set_cwd(KRefPtr<Vnode> dir) { fs_->cwd = std::move(dir); }

uint32_t FdTable::set_umask(uint32_t mask) {
  uint32_t old = fs_->mask;
  fs_->mask = mask & 0777u;
  return old;
}

KStatus FdTable::init_stdio() {
  if (auto st = init_cwd_only(); !st) return st;
  fds_.assign(3, KRefPtr<File>{});
  for (int fd = 0; fd < 3; fd++) {
    int flags = (fd == 0) ? VFS_O_RDONLY : VFS_O_WRONLY;
    auto f = File::open_console(flags);
    if (!f) {
      clear();
      return kerr(KError::Nomem);
    }
    fds_[static_cast<size_t>(fd)] = std::move(f);
  }
  return kok();
}

KStatus FdTable::init_cwd_only() {
  clear();
  fs_ = KRefPtr<FsState>::adopt(new (std::nothrow) FsState{});
  if (!fs_) return kerr(KError::Nomem);
  fs_->cwd = vfs.root();
  fs_->root = fs_->cwd;
  if (!fs_->cwd) {
    return kerr(KError::NotFound);
  }
  return kok();
}

KStatus FdTable::unshare_fs() {
  if (!fs_shared()) return kok();
  auto copy = KRefPtr<FsState>::adopt(new (std::nothrow) FsState{});
  if (!copy) return kerr(KError::Nomem);
  copy->cwd = fs_->cwd;
  copy->root = fs_->root;
  copy->mask = fs_->mask;
  fs_ = std::move(copy);
  return kok();
}

KStatus FdTable::clone_from(const FdTable& src, bool share_fs) {
  clear();
  if (!src.fs_) return kerr(KError::Inval);
  fs_ = src.fs_;
  if (!share_fs) {
    if (auto st = unshare_fs(); !st) {
      fs_.reset();
      return st;
    }
  }
  nofile_ = src.nofile_;
  cloexec_ = src.cloexec_;
  fds_.resize(src.fds_.size());
  for (size_t i = 0; i < src.fds_.size(); i++) {
    if (src.fds_[i]) {
      fds_[i] = src.fds_[i]; /* copy bumps File ref */
    }
  }
  return kok();
}

namespace {

/* Permission bits of |mode| with the process creation mask cleared.
 * umask covers the low 9 bits; set-id and sticky bits in |mode| stay. */
uint32_t masked_mode(uint32_t mode) {
  uint32_t perm = mode & 07777u;
  if (Process::current != nullptr) {
    perm &= ~Process::current->umask();
  }
  return perm;
}

}  // namespace

KResult<int> FdTable::open(std::string_view path, int flags, uint32_t mode) {
  return open_at(cwd(), path, flags, mode);
}

KResult<int> FdTable::open_at(Vnode* start, std::string_view path, int flags,
                              uint32_t mode) {
  // A failed lookup can sleep before O_CREAT walks from the same base.
  auto start_pin = KRefPtr<Vnode>::share(start);
  const bool follow_last = (flags & VFS_O_NOFOLLOW) == 0;
  KRefPtr<Vnode> parent;
  KError error;
  const bool need_parent = Landlock::active() || (flags & VFS_O_CREAT);
  auto vn = vfs.lookup(path, start, follow_last, need_parent ? &parent : nullptr,
                       &error);
  if (!vn && error != KError::NotFound) return kerr_t<int>(error);
  if (flags & VFS_O_PATH) {
    if (!vn) return kerr_t<int>(KError::NotFound);
    if ((flags & VFS_O_DIRECTORY) && vn->kind() != VnodeKind::Dir)
      return kerr_t<int>(KError::NotDir);
    std::unique_ptr<Device> path_dev(new (std::nothrow) PathHandle(std::move(vn)));
    if (!path_dev) return kerr_t<int>(KError::Nomem);
    auto file = File::adopt_device(std::move(path_dev), VFS_O_PATH);
    if (!file) return kerr_t<int>(KError::Nomem);
    return share_file(file.get(), (flags & kOPEN_CLOEXEC) != 0);
  }
  const int mode_bits = flags & VFS_O_ACCMODE;
  uint64_t access = 0;
  if (mode_bits != VFS_O_WRONLY) access |= Landlock::ReadFile;
  if (mode_bits != VFS_O_RDONLY || (flags & VFS_O_TRUNC))
    access |= Landlock::WriteFile;
  if (!vn) {
    if ((flags & VFS_O_CREAT) == 0) {
      return kerr_t<int>(KError::NotFound);
    }
    // A service may have been detached during the lookup. Create relative
    // to the directory that reported the miss, never its replacement.
    if (parent) {
      start = parent.get();
      size_t slash = path.rfind('/');
      if (slash != std::string_view::npos) path.remove_prefix(slash + 1);
    }
    auto created = vfs.create_file(path, start, masked_mode(mode), access);
    if (!created) {
      return kerr_t<int>(created.error());
    }
    vn = *created;
  } else if (!follow_last && vn->kind() == VnodeKind::Symlink) {
    return kerr_t<int>(KError::Loop);
  } else if ((flags & (VFS_O_CREAT | VFS_O_EXCL)) ==
             (VFS_O_CREAT | VFS_O_EXCL)) {
    return kerr_t<int>(KError::Exist);
  }
  if (vn->kind() == VnodeKind::Dir) {
    /* Linux: a directory may be opened read-only with or without
     * O_DIRECTORY. Write access is EISDIR. */
    if ((flags & VFS_O_ACCMODE) != VFS_O_RDONLY) {
      return kerr_t<int>(KError::IsDir);
    }
  } else if ((flags & VFS_O_DIRECTORY) != 0) {
    return kerr_t<int>(KError::NotDir);
  }
  if (!Landlock::allows(vn.get(), vn->kind() == VnodeKind::Dir
                                     ? Landlock::ReadDir : access, parent.get())) {
    return kerr_t<int>(KError::Acces);
  }
  // Only a writable service's regular files accept write opens or O_TRUNC.
  if (vn->image_busy() && (access & Landlock::WriteFile)) {
    return kerr_t<int>(KError::Busy);
  }
  if (vn->fs() && vn->fs()->service_backed() && (access & Landlock::WriteFile) &&
      (!vn->fs()->service_writable() || vn->kind() != VnodeKind::Reg)) {
    return kerr_t<int>(KError::Notsup);
  }
  if (vn->kind() == VnodeKind::Fifo) {
    return open_fifo(vn.get(), flags);
  }
  if ((flags & VFS_O_TRUNC) != 0 && vn->kind() == VnodeKind::Reg) {
    if (vn->fs() != nullptr && vn->fs_id() != 0) {
      auto st = vn->fs()->truncate(vn->fs_id(), 0);
      if (!st && (vn->fs()->service_backed() || st.error() == KError::Busy))
        return kerr_t<int>(st.error());
      if (st && vn->has_shm_pages()) (void)vn->resize(0);
    } else {
      if (auto st = vn->truncate(); !st) return kerr_t<int>(st.error());
    }
    InotifyNotify::modified(vn.get());
    InotifyNotify::attrib(vn.get());
  }
  int fd = alloc_fd();
  if (fd < 0) {
    return kerr_t<int>(KError::Nomem);
  }
  if (vn->kind() == VnodeKind::Console) {
    uint32_t rdev = vn->rdev();
    if (rdev == 0) {
      rdev = VFS_RDEV_CONSOLE;
    }
    auto opened = DevRegistry::open(rdev, flags);
    if (!opened) {
      if (rdev != VFS_RDEV_CONSOLE && rdev != VFS_RDEV_TTY) {
        return kerr_t<int>(opened.error());
      }
    } else {
      auto f = File::adopt_device(std::move(*opened), flags);
      if (!f) {
        return kerr_t<int>(KError::Nomem);
      }
      fds_[static_cast<size_t>(fd)] = std::move(f);
      return fd;
    }
  }
  InotifyNotify::opened(vn.get());
  auto f = File::open(std::move(vn), flags);
  if (!f) {
    return kerr_t<int>(KError::Inval);
  }
  // File::open can sleep for a service inode. Another thread may have
  // claimed the free slot while we were waiting.
  if (get(fd)) {
    fd = alloc_fd();
    if (fd < 0) return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd)] = std::move(f);
  apply_open_flags(fd, flags);
  return fd;
}

KStatus FdTable::mkdir(std::string_view path, Vnode* base, uint32_t mode) {
  return vfs.mkdir(path, base, masked_mode(mode));
}

KResult<int> FdTable::open_fifo(Vnode* vn, int flags) {
  FifoState* fifo = vn->fifo();
  if (fifo == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  KRefPtr<Pipe> pipe;
  bool block = false;
  bool read_end = false;
  bool write_end = false;
  int64_t began = fifo->begin_open(flags, &pipe, &block, &read_end, &write_end);
  if (began < 0) {
    if (began == -DAVEOS_ENXIO) {
      return kerr_t<int>(KError::Nxio);
    }
    if (began == -DAVEOS_ENOMEM) {
      return kerr_t<int>(KError::Nomem);
    }
    return kerr_t<int>(KError::Inval);
  }
  auto file = fifo_make_file(KRefPtr<Vnode>::share(vn), std::move(pipe),
                             read_end, write_end, flags);
  if (!file) {
    fifo->close_end(read_end, write_end);
    return kerr_t<int>(KError::Nomem);
  }
  int fd = alloc_fd();
  if (fd < 0) {
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd)] = std::move(file);
  apply_open_flags(fd, flags);
  /* Counts are up, so anyone already waiting on this direction can run. */
  fifo->wake();
  if (!block) {
    return fd;
  }
  Thread* self = scheduler.current;
  if (self == nullptr) {
    (void)close(fd);
    return kerr_t<int>(KError::Inval);
  }
  int queued = fifo->enqueue(self, fd, write_end && !read_end);
  if (queued < 0) {
    (void)close(fd);
    return kerr_t<int>(KError::Nomem);
  }
  if (queued == 0) {
    return fd;
  }
  thread_arm_io_cancel(*self, FifoState::cancel_open, fifo, 0, false);
  self->state = THREAD_WAITING;
  int64_t woke = thread_wait_io();
  if (woke < 0) {
    (void)close(fd);
    return kerr_t<int>(KError::Intr);
  }
  return static_cast<int>(woke);
}

KStatus FdTable::mkfifo(std::string_view path, Vnode* base, uint32_t mode) {
  return vfs.mkfifo(path, base, masked_mode(mode));
}

KStatus FdTable::mknod(std::string_view path, Vnode* base, uint32_t mode,
                       uint32_t rdev) {
  uint32_t type = mode & VFS_S_IFMT;
  return vfs.mknod(path, base, type | masked_mode(mode), rdev);
}

KStatus FdTable::symlink(std::string_view target, std::string_view link,
                         Vnode* base) {
  return vfs.symlink(target, link, base);
}

KStatus FdTable::hardlink(std::string_view target, Vnode* target_base,
                          std::string_view link, Vnode* link_base) {
  return vfs.hardlink(target, target_base, link, link_base);
}

KResult<int64_t> FdTable::readlink(std::string_view path, uintptr_t buf_uaddr,
                                   size_t buflen, Vnode* base) {
  return vfs.readlink(path, buf_uaddr, buflen, base);
}

KStatus FdTable::unlink(std::string_view path, Vnode* base) {
  return vfs.unlink(path, base);
}

KStatus FdTable::unlinkat(std::string_view path, Vnode* base, int flags) {
  constexpr int kAtRemoveDir = 0x200;
  if ((flags & ~kAtRemoveDir) != 0) {
    return kerr(KError::Inval);
  }
  auto base_pin = KRefPtr<Vnode>::share(base);
  KError error;
  auto vn = vfs.lookup(path, base, false, nullptr, &error);
  if (!vn) {
    return kerr(error);
  }
  if ((flags & kAtRemoveDir) != 0) {
    if (vn->kind() != VnodeKind::Dir) {
      return kerr(KError::NotDir);
    }
  } else if (vn->kind() == VnodeKind::Dir) {
    return kerr(KError::IsDir);
  }
  // Do not count this type check as an open inode. The writable service
  // checks the type again under its namespace lock before removing it.
  vn.reset();
  return vfs.unlink(path, base, (flags & kAtRemoveDir) != 0);
}

KStatus FdTable::rename(std::string_view from, Vnode* from_base,
                        std::string_view to, Vnode* to_base) {
  return vfs.rename(from, from_base, to, to_base);
}

KStatus FdTable::status(std::string_view path, bool follow,
                        uintptr_t status_uaddr) {
  return status_at(path, follow, status_uaddr, cwd());
}

KStatus FdTable::status_at(std::string_view path, bool follow,
                           uintptr_t status_uaddr, Vnode* base,
                           bool linux_stat) {
  if (status_uaddr == 0) {
    return kerr(KError::Inval);
  }
  DaveWireStatus wire{};
  if (auto st = vfs.status(path, follow, &wire, base); !st) {
    return st;
  }
  if (linux_stat) {
    LinuxStat out{};
    fill_linux_stat(&out, wire);
    if (!UAccess::copyout(status_uaddr, &out, sizeof(out))) {
      return kerr(KError::Fault);
    }
    return kok();
  }
  if (!UAccess::copyout(status_uaddr, &wire, sizeof(wire))) {
    return kerr(KError::Fault);
  }
  return kok();
}

KStatus FdTable::fstatus(int fd, uintptr_t status_uaddr, bool linux_stat) {
  auto f = get_ref(fd);
  if (f == nullptr || status_uaddr == 0) {
    return kerr(KError::Inval);
  }
  DaveWireStatus wire{};
  if (auto st = f->fill_status(&wire); !st) {
    return st;
  }
  if (linux_stat) {
    LinuxStat out{};
    fill_linux_stat(&out, wire);
    if (!UAccess::copyout(status_uaddr, &out, sizeof(out))) {
      return kerr(KError::Fault);
    }
    return kok();
  }
  if (!UAccess::copyout(status_uaddr, &wire, sizeof(wire))) {
    return kerr(KError::Fault);
  }
  return kok();
}

KStatus FdTable::chmod(std::string_view path, uint32_t mode, bool follow,
                       Vnode* base) {
  return vfs.set_permissions(path, mode, follow, base);
}

KStatus FdTable::chown(std::string_view path, uint32_t uid, uint32_t gid,
                       bool follow, Vnode* base) {
  return vfs.set_owner(path, uid, gid, follow, base);
}

KStatus FdTable::set_mtime(std::string_view path, int64_t ns) {
  return vfs.set_mtime_ns(path, ns, cwd());
}

KStatus FdTable::fchmod(int fd, uint32_t mode) {
  auto f = get_ref(fd);
  if (f == nullptr) {
    return kerr(KError::Inval);
  }
  Vnode* vn = f->vnode();
  if (vn == nullptr) {
    return kerr(KError::Inval);
  }
  if (vn->kind() == VnodeKind::Block) {
    return kerr(KError::Inval);
  }
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    if (auto st = vn->fs()->set_mode(vn->fs_id(), mode); !st) {
      return st;
    }
  }
  vn->set_permissions(mode);
  return kok();
}

KStatus FdTable::fchown(int fd, uint32_t uid, uint32_t gid) {
  auto f = get_ref(fd);
  if (f == nullptr) {
    return kerr(KError::Inval);
  }
  Vnode* vn = f->vnode();
  if (vn == nullptr) {
    return kerr(KError::Inval);
  }
  if (vn->kind() == VnodeKind::Block) {
    return kerr(KError::Inval);
  }
  constexpr uint32_t kLeave = 0xffffffffu;
  bool set_uid = uid != kLeave;
  bool set_gid = gid != kLeave;
  if (!set_uid && !set_gid) {
    return kok();
  }
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    if (auto st = vn->fs()->set_owner(vn->fs_id(), set_uid ? uid : 0,
                                      set_gid ? gid : 0, set_uid, set_gid);
        !st) {
      return st;
    }
  }
  vn->set_owner(set_uid ? uid : 0, set_gid ? gid : 0, set_uid, set_gid);
  return kok();
}

static KStatus apply_times(Vnode* vn, int64_t atime_ns, int64_t mtime_ns,
                           bool set_atime, bool set_mtime) {
  if (vn == nullptr) {
    return kerr(KError::Inval);
  }
  if (vn->kind() == VnodeKind::Console || vn->kind() == VnodeKind::Block) {
    return kerr(KError::Inval);
  }
  if ((set_atime || set_mtime) && vn->fs() && vn->fs_id()) {
    if (auto st = vn->fs()->set_times(vn->fs_id(), atime_ns, mtime_ns,
                                       set_atime, set_mtime); !st) return st;
  }
  if (set_mtime) {
    vn->set_mtime_ns(mtime_ns);
  }
  if (set_atime) {
    vn->set_atime_ns(atime_ns);
  }
  return kok();
}

KStatus FdTable::utimens(std::string_view path, Vnode* base, bool follow,
                         int64_t atime_ns, int64_t mtime_ns, bool set_atime,
                         bool set_mtime) {
  KError error;
  auto vn = vfs.lookup(path, base, follow, nullptr, &error);
  if (!vn) {
    return kerr(error);
  }
  return apply_times(vn.get(), atime_ns, mtime_ns, set_atime, set_mtime);
}

KStatus FdTable::futimens(int fd, int64_t atime_ns, int64_t mtime_ns,
                          bool set_atime, bool set_mtime) {
  auto f = get_ref(fd);
  if (f == nullptr) {
    return kerr(KError::Inval);
  }
  return apply_times(f->vnode(), atime_ns, mtime_ns, set_atime, set_mtime);
}

KStatus FdTable::chdir(std::string_view path) {
  auto vn = vfs.lookup(path, cwd());
  if (!vn) {
    return kerr(KError::NotFound);
  }
  if (vn->kind() != VnodeKind::Dir) {
    return kerr(KError::NotDir);
  }
  set_cwd(std::move(vn));
  return kok();
}

KStatus FdTable::fchdir(int fd) {
  File* f = get(fd);
  if (f == nullptr) {
    return kerr(KError::Inval);
  }
  Vnode* vn = f->path_node();
  if (vn == nullptr || vn->kind() != VnodeKind::Dir) {
    return kerr(KError::NotDir);
  }
  set_cwd(KRefPtr<Vnode>::share(vn));
  return kok();
}

KStatus FdTable::chroot(std::string_view path) {
  auto vn = vfs.lookup(path, cwd());
  if (!vn) {
    return kerr(KError::NotFound);
  }
  if (vn->kind() != VnodeKind::Dir) {
    return kerr(KError::NotDir);
  }
  fs_->root = vn;
  set_cwd(std::move(vn));
  return kok();
}

KStatus FdTable::getcwd(uintptr_t user_buf, size_t buflen) {
  if (cwd() == nullptr || buflen == 0) {
    return kerr(KError::Inval);
  }
  char tmp[VFS_NAME_MAX];
  if (auto st = vfs.format_path(cwd(), tmp, sizeof(tmp)); !st) {
    return st;
  }
  size_t n = 0;
  while (tmp[n] != '\0') {
    n++;
  }
  if (n + 1 > buflen) {
    return kerr(KError::Nomem);
  }
  if (!UAccess::copyout(user_buf, tmp, n + 1)) {
    return kerr(KError::Fault);
  }
  return kok();
}

KResult<int> FdTable::opendir(std::string_view path) {
  auto vn = vfs.lookup(path, cwd());
  if (!vn) {
    return kerr_t<int>(KError::NotFound);
  }
  if (vn->kind() != VnodeKind::Dir) {
    return kerr_t<int>(KError::Inval);
  }
  if (!Landlock::allows(vn.get(), Landlock::ReadDir))
    return kerr_t<int>(KError::Acces);
  int fd = alloc_fd();
  if (fd < 0) {
    return kerr_t<int>(KError::Nomem);
  }
  auto f = File::open(std::move(vn), VFS_O_RDONLY);
  if (!f) {
    return kerr_t<int>(KError::Inval);
  }
  fds_[static_cast<size_t>(fd)] = std::move(f);
  return fd;
}

KResult<int64_t> FdTable::readdir(int fd, uintptr_t entry_uaddr) {
  auto f = get_ref(fd);
  if (f == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return f->readdir(entry_uaddr);
}

KResult<int64_t> FdTable::getdents64(int fd, uintptr_t buf_uaddr, size_t count) {
  auto f = get_ref(fd);
  if (f == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return f->getdents64(buf_uaddr, count);
}

KStatus FdTable::closedir(int fd) { return close(fd); }

KStatus FdTable::close(int fd) {
  File* f = get(fd);
  if (f == nullptr) {
    return kerr(KError::Inval);
  }
  if (Process::current != nullptr) {
    FileLock::release_posix(Process::current, f);
  }
  // Finish clearing the slot before last close can sleep releasing a mount.
  cloexec_clear(static_cast<size_t>(fd));
  fds_[static_cast<size_t>(fd)].reset();
  return kok();
}

static KStatus resize_reg(Vnode* vn, int64_t length) {
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    if (static_cast<uint64_t>(length) > UINT32_MAX) {
      return kerr(KError::Inval);
    }
    auto st = vn->fs()->truncate(vn->fs_id(), static_cast<uint32_t>(length));
    if (st && vn->has_shm_pages()) (void)vn->resize(static_cast<size_t>(length));
    return st;
  }
  return vn->resize(static_cast<size_t>(length));
}

KStatus FdTable::ftruncate(int fd, int64_t length) {
  if (length < 0) {
    return kerr(KError::Inval);
  }
  auto f = get_ref(fd);
  if (f == nullptr) {
    return kerr(KError::Inval);
  }
  Vnode* vn = f->vnode();
  if (vn == nullptr || vn->kind() != VnodeKind::Reg) {
    return kerr(KError::Inval);
  }
  if (vn->fs() && vn->fs()->service_writable() &&
      (f->status_flags() & VFS_O_ACCMODE) == VFS_O_RDONLY) {
    return kerr(KError::Badf);
  }
  auto st = resize_reg(vn, length);
  if (st) {
    InotifyNotify::modified(vn);
    InotifyNotify::attrib(vn);
  }
  return st;
}

KStatus FdTable::truncate_path(std::string_view path, int64_t length) {
  if (length < 0) {
    return kerr(KError::Inval);
  }
  KRefPtr<Vnode> parent;
  KError error;
  auto vn = vfs.lookup(path, cwd(), true, Landlock::active() ? &parent : nullptr,
                       &error);
  if (!vn) return kerr(error);
  if (vn->kind() != VnodeKind::Reg) {
    return kerr(KError::Inval);
  }
  if (vn->fs() && vn->fs()->service_writable() &&
      !Landlock::allows(vn.get(), Landlock::WriteFile, parent.get())) {
    return kerr(KError::Acces);
  }
  auto st = resize_reg(vn.get(), length);
  if (st) {
    InotifyNotify::modified(vn.get());
    InotifyNotify::attrib(vn.get());
  }
  return st;
}

KStatus FdTable::fsync(int fd) {
  auto f = get_ref(fd);
  if (f == nullptr) {
    return kerr(KError::Inval);
  }
  if (Device* dev = f->device(); dev && (dev->mode() & VFS_S_IFMT) == VFS_S_IFBLK) {
    return f->sync_now();
  }
  Vnode* vn = f->vnode();
  if (vn == nullptr ||
      (vn->kind() != VnodeKind::Reg && vn->kind() != VnodeKind::Dir)) {
    return kerr(KError::Inval);
  }
  return f->sync_now();
}

KStatus FdTable::fallocate(int fd, int mode, int64_t offset, int64_t len) {
  if (mode != 0 && mode != kFallocKeepSize) {
    return kerr(KError::Inval);
  }
  if (offset < 0 || len <= 0 ||
      static_cast<uint64_t>(offset) + static_cast<uint64_t>(len) >
          static_cast<uint64_t>(INT64_MAX)) {
    return kerr(KError::Inval);
  }
  int64_t end = offset + len;
  /* Pin the file (and thus its vnode) across resize_reg, which can sleep
   * allocating pages while a sibling thread closes the descriptor. */
  KRefPtr<File> f = get_ref(fd);
  if (f.get() == nullptr) {
    return kerr(KError::Inval);
  }
  Vnode* vn = f->vnode();
  if (vn == nullptr || vn->kind() != VnodeKind::Reg) {
    return kerr(KError::Inval);
  }
  if (vn->fs() && vn->fs()->service_writable()) return kerr(KError::Notsup);
  if (mode == kFallocKeepSize || static_cast<uint64_t>(end) <= vn->size()) {
    return kok();
  }
  return resize_reg(vn, end);
}

KStatus FdTable::fadvise(int fd, int64_t offset, int64_t len, int advice) {
  if (advice < 0 || advice > 5 || offset < 0 || len < 0) {
    return kerr(KError::Inval);
  }
  File* f = get(fd);
  if (f == nullptr || !f->seekable()) {
    return kerr(KError::Inval);
  }
  (void)offset;
  (void)len;
  return kok();
}

KResult<int> FdTable::dup(int oldfd) {
  if (get(oldfd) == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  int nfd = alloc_fd();
  if (nfd < 0) {
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(nfd)] = fds_[static_cast<size_t>(oldfd)];
  /* POSIX: dup clears FD_CLOEXEC on the new descriptor. */
  cloexec_clear(static_cast<size_t>(nfd));
  return nfd;
}

KResult<int> FdTable::dup2(int oldfd, int newfd) {
  if (get(oldfd) == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  if (newfd < 0 || static_cast<size_t>(newfd) >= nofile_ ||
      static_cast<size_t>(newfd) >= VFS_MAX_FDS) {
    return kerr_t<int>(KError::Inval);
  }
  if (oldfd == newfd) {
    return newfd;
  }
  if (fds_.size() <= static_cast<size_t>(newfd)) {
    fds_.resize(static_cast<size_t>(newfd) + 1u);
  }
  fds_[static_cast<size_t>(newfd)] = fds_[static_cast<size_t>(oldfd)];
  cloexec_clear(static_cast<size_t>(newfd));
  return newfd;
}

KResult<int> FdTable::dup3(int oldfd, int newfd, int flags) {
  constexpr int kOCloexec = 02000000;
  if ((flags & ~kOCloexec) != 0) {
    return kerr_t<int>(KError::Inval);
  }
  if (oldfd == newfd) {
    return kerr_t<int>(KError::Inval);
  }
  auto nfd = dup2(oldfd, newfd);
  if (!nfd) {
    return nfd;
  }
  if ((flags & kOCloexec) != 0) {
    cloexec_set(static_cast<size_t>(*nfd), true);
  }
  return nfd;
}

KResult<int64_t> FdTable::read(int fd, uintptr_t user_buf, size_t len) {
  KRefPtr<File> f = get_ref(fd);
  if (!f) {
    return kerr_t<int64_t>(KError::Badf);
  }
  return f->read(user_buf, len);
}

KResult<int64_t> FdTable::write(int fd, uintptr_t user_buf, size_t len) {
  KRefPtr<File> f = get_ref(fd);
  if (!f) {
    return kerr_t<int64_t>(KError::Badf);
  }
  return f->write(user_buf, len);
}

KResult<int64_t> FdTable::ioctl(int fd, unsigned long req, uintptr_t arg) {
  KRefPtr<File> f = get_ref(fd);
  if (!f) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return f->ioctl(req, arg);
}

KResult<int64_t> FdTable::lseek(int fd, int64_t offset, int whence) {
  KRefPtr<File> f = get_ref(fd);
  if (!f) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return f->seek(offset, whence);
}

KStatus FdTable::realpath(std::string_view path, uintptr_t buf_uaddr,
                          size_t buflen) {
  if (buflen == 0 || buf_uaddr == 0) {
    return kerr(KError::Inval);
  }
  char tmp[VFS_NAME_MAX];
  if (auto st = vfs.realpath(path, cwd(), tmp, sizeof(tmp)); !st) {
    return st;
  }
  size_t n = 0;
  while (tmp[n] != '\0') {
    n++;
  }
  if (n + 1 > buflen) {
    return kerr(KError::Nomem);
  }
  if (!UAccess::copyout(buf_uaddr, tmp, n + 1)) {
    return kerr(KError::Fault);
  }
  return kok();
}

KStatus FdTable::pipe(uintptr_t user_fds, int flags) {
  auto pipe = Pipe::create_user();
  if (!pipe) {
    return kerr(KError::Nomem);
  }
  auto r = File::open_pipe(pipe, false);
  auto w = File::open_pipe(pipe, true);
  if (!r || !w) {
    r.reset();
    w.reset();
    return kerr(KError::Nomem);
  }

  int fd0 = alloc_fd();
  if (fd0 < 0) {
    r.reset();
    w.reset();
    return kerr(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd0)] = std::move(r);

  int fd1 = alloc_fd();
  if (fd1 < 0) {
    fds_[static_cast<size_t>(fd0)].reset();
    w.reset();
    return kerr(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd1)] = std::move(w);

  apply_open_flags(fd0, flags);
  apply_open_flags(fd1, flags);
  int out[2] = {fd0, fd1};
  if (!UAccess::copyout(user_fds, out, sizeof(out))) {
    fds_[static_cast<size_t>(fd0)].reset();
    fds_[static_cast<size_t>(fd1)].reset();
    return kerr(KError::Fault);
  }
  return kok();
}

KResult<int> FdTable::pipe_reader(int fd) {
  File* f = get(fd);
  Pipe* pipe = f != nullptr ? f->pipe() : nullptr;
  if (pipe == nullptr && f != nullptr) {
    if (UnixSock* sock = f->unix_sock()) {
      pipe = sock->inbound();
    }
  }
  if (pipe == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  auto index = pipe->add_fanout_reader();
  if (!index) {
    return kerr_t<int>(index.error());
  }
  auto held = KRefPtr<Pipe>::share(pipe);
  auto created = File::open_pipe_fanout(held, *index);
  if (!created) {
    pipe->close_fanout(*index);
    return kerr_t<int>(KError::Nomem);
  }
  int nfd = alloc_fd();
  if (nfd < 0) {
    created.reset();
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(nfd)] = std::move(created);
  return nfd;
}

KResult<int64_t> FdTable::pipe_msg(int fd, uintptr_t user_msg) {
  KRefPtr<File> f = get_ref(fd);
  if (!f || user_msg == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  Pipe* pipe = f->pipe();
  int index = -1;
  if (pipe != nullptr) {
    if (f->pipe_write_end()) {
      return kerr_t<int64_t>(KError::Inval);
    }
    index = f->pipe_fanout();
  } else if (UnixSock* sock = f->unix_sock()) {
    pipe = sock->inbound();
  }
  if (pipe == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return pipe->read_msg(index, user_msg);
}

KResult<int> FdTable::eventfd(uint64_t initval, uint32_t flags) {
  auto owned = EventFd::create(initval, flags);
  if (!owned) {
    return kerr_t<int>(KError::Inval);
  }
  auto f = File::open_eventfd(std::move(owned));
  if (!f) {
    return kerr_t<int>(KError::Nomem);
  }
  int fd = alloc_fd();
  if (fd < 0) {
    f.reset();
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd)] = std::move(f);
  return fd;
}

KResult<int> FdTable::pmem_create(size_t size, uint32_t flags) {
  auto owned = PmemBuf::create(size, flags);
  if (!owned) {
    return kerr_t<int>(KError::Nomem);
  }
  const bool cloexec = (flags & DAVEOS_PMEM_CLOEXEC) != 0;
  auto f = File::open_pmem(std::move(owned));
  if (!f) {
    return kerr_t<int>(KError::Nomem);
  }
  int fd = alloc_fd();
  if (fd < 0) {
    f.reset();
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd)] = std::move(f);
  if (cloexec) {
    cloexec_set(static_cast<size_t>(fd), true);
  }
  return fd;
}

KStatus FdTable::pmem_info(int fd, uintptr_t info_uaddr) {
  File* f = get(fd);
  if (f == nullptr) {
    return kerr(KError::Inval);
  }
  PmemBuf* buf = f->pmem();
  if (buf == nullptr) {
    return kerr(KError::Inval);
  }
  DaveOsPmemInfo info{};
  info.phys = buf->phys();
  info.size = buf->size();
  info.flags = 0;
  if (info_uaddr == 0 ||
      !UAccess::copyout(info_uaddr, &info, sizeof(info))) {
    return kerr(KError::Fault);
  }
  return kok();
}

KStatus FdTable::pmem_sync(int fd, int op, size_t off, size_t len) {
  File* f = get(fd);
  if (f == nullptr) {
    return kerr(KError::Inval);
  }
  PmemBuf* buf = f->pmem();
  if (buf == nullptr) {
    return kerr(KError::Inval);
  }
  return buf->sync(op, off, len);
}

KResult<int> FdTable::signalfd(int fd, uint64_t mask, uint32_t flags) {
  if (fd != -1) {
    File* f = get(fd);
    if (f == nullptr || f->signalfd() == nullptr) {
      return kerr_t<int>(KError::Inval);
    }
    f->signalfd()->set_mask(mask);
    return fd;
  }
  auto owned = SignalFd::create(mask, flags);
  if (!owned) {
    return kerr_t<int>(KError::Inval);
  }
  int open_flags = 0;
  if ((flags & DAVEOS_SFD_NONBLOCK) != 0) {
    open_flags |= VFS_O_NONBLOCK;
  }
  auto f = File::open_signalfd(std::move(owned), open_flags);
  if (!f) {
    return kerr_t<int>(KError::Nomem);
  }
  int nfd = alloc_fd();
  if (nfd < 0) {
    f.reset();
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(nfd)] = std::move(f);
  if ((flags & DAVEOS_SFD_CLOEXEC) != 0) {
    cloexec_set(static_cast<size_t>(nfd), true);
  }
  return nfd;
}

KResult<int> FdTable::inotify_init1(uint32_t flags) {
  auto owned = Inotify::create(flags);
  if (!owned) {
    return kerr_t<int>(KError::Inval);
  }
  int open_flags = 0;
  if ((flags & DAVEOS_IN_NONBLOCK) != 0) {
    open_flags |= VFS_O_NONBLOCK;
  }
  auto f = File::open_inotify(std::move(owned), open_flags);
  if (!f) {
    return kerr_t<int>(KError::Nomem);
  }
  int nfd = alloc_fd();
  if (nfd < 0) {
    f.reset();
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(nfd)] = std::move(f);
  if ((flags & DAVEOS_IN_CLOEXEC) != 0) {
    cloexec_set(static_cast<size_t>(nfd), true);
  }
  return nfd;
}

KResult<int> FdTable::inotify_add_watch(int fd, std::string_view path,
                                        uint32_t mask) {
  auto f = get_ref(fd);
  if (f == nullptr || f->inotify() == nullptr) {
    return kerr_t<int>(KError::Badf);
  }
  const bool follow = (mask & DAVEOS_IN_DONT_FOLLOW) == 0;
  auto vn = vfs.lookup(path, cwd(), follow);
  if (!vn) {
    return kerr_t<int>(KError::NotFound);
  }
  return f->inotify()->add_watch(vn.get(), mask);
}

KStatus FdTable::inotify_rm_watch(int fd, int wd) {
  File* f = get(fd);
  if (f == nullptr || f->inotify() == nullptr) {
    return kerr(KError::Badf);
  }
  return f->inotify()->rm_watch(wd);
}

KResult<int> FdTable::timerfd_create(int clockid, uint32_t flags) {
  auto owned = TimerFd::create(clockid, flags);
  if (!owned) {
    return kerr_t<int>(KError::Inval);
  }
  auto f = File::open_timerfd(std::move(owned));
  if (!f) {
    return kerr_t<int>(KError::Nomem);
  }
  int fd = alloc_fd();
  if (fd < 0) {
    f.reset();
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd)] = std::move(f);
  return fd;
}

KStatus FdTable::timerfd_settime(int fd, int flags, uintptr_t new_uaddr,
                                 uintptr_t old_uaddr) {
  /* Pin the file: the copyin below can sleep, and a sibling thread may
   * close the descriptor meanwhile. */
  KRefPtr<File> f = get_ref(fd);
  if (f.get() == nullptr || f->timerfd() == nullptr || new_uaddr == 0) {
    return kerr(KError::Inval);
  }
  DaveItimerspec neu{};
  if (!UAccess::copyin(&neu, new_uaddr, sizeof(neu))) {
    return kerr(KError::Fault);
  }
  DaveItimerspec old{};
  DaveItimerspec* old_ptr = old_uaddr != 0 ? &old : nullptr;
  if (auto st = f->timerfd()->settime(flags, neu, old_ptr); !st) {
    return st;
  }
  if (old_uaddr != 0) {
    if (!UAccess::copyout(old_uaddr, &old, sizeof(old))) {
      return kerr(KError::Fault);
    }
  }
  return kok();
}

KStatus FdTable::timerfd_gettime(int fd, uintptr_t curr_uaddr) {
  KRefPtr<File> f = get_ref(fd);
  if (f.get() == nullptr || f->timerfd() == nullptr || curr_uaddr == 0) {
    return kerr(KError::Inval);
  }
  DaveItimerspec cur{};
  if (auto st = f->timerfd()->gettime(&cur); !st) {
    return st;
  }
  if (!UAccess::copyout(curr_uaddr, &cur, sizeof(cur))) {
    return kerr(KError::Fault);
  }
  return kok();
}

int FdTable::poll_once(DavePollFd* fds, unsigned nfds) {
  int nready = 0;
  for (unsigned i = 0; i < nfds; i++) {
    fds[i].revents = 0;
    if (fds[i].fd < 0) {
      continue;
    }
    KRefPtr<File> f = get_ref(fds[i].fd);
    if (!f) {
      fds[i].revents = static_cast<int16_t>(DAVEOS_POLLNVAL);
      nready++;
      continue;
    }
    uint16_t got = f->poll(static_cast<uint16_t>(fds[i].events));
    fds[i].revents = static_cast<int16_t>(got);
    if (got != 0) {
      nready++;
    }
  }
  return nready;
}

KResult<int> FdTable::poll(uintptr_t ufds, unsigned nfds, int timeout_ms) {
  /* Bound by RLIMIT_NOFILE (nofile_) and the caller's buffer; no fixed nfds cap. */
  if (nfds > nofile_ || (nfds > 0 && ufds == 0) ||
      (nfds > 0 && nfds > SIZE_MAX / sizeof(DavePollFd))) {
    return kerr_t<int>(KError::Inval);
  }
  DavePollFd* local = nullptr;
  PollWaiter* waiters = nullptr;
  if (nfds > 0) {
    local = new (std::nothrow) DavePollFd[nfds];
    waiters = new (std::nothrow) PollWaiter[nfds];
    if (local == nullptr || waiters == nullptr) {
      delete[] local;
      delete[] waiters;
      return kerr_t<int>(KError::Nomem);
    }
    if (!UAccess::copyin(local, ufds, nfds * sizeof(DavePollFd))) {
      delete[] local;
      delete[] waiters;
      return kerr_t<int>(KError::Fault);
    }
  }

  const bool wait_forever = timeout_ms < 0;
  uint32_t deadline = 0;
  if (!wait_forever && timeout_ms > 0) {
    uint32_t ticks_wait =
        static_cast<uint32_t>((timeout_ms + static_cast<int>(k_ms_per_tick) - 1) /
                              static_cast<int>(k_ms_per_tick));
    if (ticks_wait == 0) {
      ticks_wait = 1;
    }
    deadline = scheduler.ticks + ticks_wait;
  }

  for (;;) {
    int nready = poll_once(local, nfds);
    if (nready > 0 || timeout_ms == 0) {
      if (nfds > 0 &&
          !UAccess::copyout(ufds, local, nfds * sizeof(DavePollFd))) {
        delete[] local;
        delete[] waiters;
        return kerr_t<int>(KError::Fault);
      }
      delete[] local;
      delete[] waiters;
      return nready;
    }
    if (!wait_forever && scheduler.ticks >= deadline) {
      if (nfds > 0 &&
          !UAccess::copyout(ufds, local, nfds * sizeof(DavePollFd))) {
        delete[] local;
        delete[] waiters;
        return kerr_t<int>(KError::Fault);
      }
      delete[] local;
      delete[] waiters;
      return 0;
    }

    if (Process::has_actionable_signal()) {
      delete[] local;
      delete[] waiters;
      return kerr_t<int>(KError::Intr);
    }

    File** pinned = nfds > 0 ? new (std::nothrow) File*[nfds] : nullptr;
    if (nfds > 0 && pinned == nullptr) {
      delete[] local;
      delete[] waiters;
      return kerr_t<int>(KError::Nomem);
    }
    for (unsigned i = 0; i < nfds; i++) {
      waiters[i] = PollWaiter{};
      waiters[i].thread = scheduler.current;
      pinned[i] = get(local[i].fd);
      if (pinned[i]) {
        pinned[i]->ref_poll_pin();
        pinned[i]->poll_subscribe(waiters[i]);
      }
    }
    nready = poll_once(local, nfds);
    if (nready == 0 && !any_waiter_signaled(waiters, nfds)) {
      poll_park(waiters, nfds, deadline, wait_forever);
    }
    drop_poll_pins(pinned, waiters, nfds);
    /* Signal or THREAD_KICK wake: return EINTR when no fds became ready. */
    if (nready == 0 && (take_kick() || poll_interrupted())) {
      delete[] local;
      delete[] waiters;
      return kerr_t<int>(KError::Intr);
    }
  }
}

KResult<int> FdTable::select(int nfds, uintptr_t read_uaddr,
                             uintptr_t write_uaddr, uintptr_t except_uaddr,
                             uintptr_t tv_uaddr) {
  if (nfds < 0 || nfds > static_cast<int>(DAVEOS_FD_SETSIZE)) {
    return kerr_t<int>(KError::Inval);
  }

  DaveFdSet read_set{};
  DaveFdSet write_set{};
  DaveFdSet except_set{};
  dave_fd_zero(&read_set);
  dave_fd_zero(&write_set);
  dave_fd_zero(&except_set);
  if (read_uaddr != 0 &&
      !UAccess::copyin(&read_set, read_uaddr, sizeof(read_set))) {
    return kerr_t<int>(KError::Fault);
  }
  if (write_uaddr != 0 &&
      !UAccess::copyin(&write_set, write_uaddr, sizeof(write_set))) {
    return kerr_t<int>(KError::Fault);
  }
  if (except_uaddr != 0 &&
      !UAccess::copyin(&except_set, except_uaddr, sizeof(except_set))) {
    return kerr_t<int>(KError::Fault);
  }

  int timeout_ms = -1;
  if (tv_uaddr != 0) {
    DaveTimeval tv{};
    if (!UAccess::copyin(&tv, tv_uaddr, sizeof(tv))) {
      return kerr_t<int>(KError::Fault);
    }
    if (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec >= 1000000) {
      return kerr_t<int>(KError::Inval);
    }
    int64_t ms = tv.tv_sec * 1000 + tv.tv_usec / 1000;
    if (ms > 0x7fffffff) {
      ms = 0x7fffffff;
    }
    timeout_ms = static_cast<int>(ms);
  }
  return select_timeout(nfds, read_uaddr, write_uaddr, except_uaddr,
                        timeout_ms);
}

KResult<int> FdTable::select_timeout(int nfds, uintptr_t read_uaddr,
                                     uintptr_t write_uaddr,
                                     uintptr_t except_uaddr, int timeout_ms) {
  if (nfds < 0 || nfds > static_cast<int>(DAVEOS_FD_SETSIZE)) {
    return kerr_t<int>(KError::Inval);
  }

  DaveFdSet read_set{};
  DaveFdSet write_set{};
  DaveFdSet except_set{};
  dave_fd_zero(&read_set);
  dave_fd_zero(&write_set);
  dave_fd_zero(&except_set);
  if (read_uaddr != 0 &&
      !UAccess::copyin(&read_set, read_uaddr, sizeof(read_set))) {
    return kerr_t<int>(KError::Fault);
  }
  if (write_uaddr != 0 &&
      !UAccess::copyin(&write_set, write_uaddr, sizeof(write_set))) {
    return kerr_t<int>(KError::Fault);
  }
  if (except_uaddr != 0 &&
      !UAccess::copyin(&except_set, except_uaddr, sizeof(except_set))) {
    return kerr_t<int>(KError::Fault);
  }

  unsigned n = 0;
  for (int fd = 0; fd < nfds; fd++) {
    uint16_t ev = 0;
    if (read_uaddr != 0 && dave_fd_isset(&read_set, fd)) {
      ev |= DAVEOS_POLLIN;
    }
    if (write_uaddr != 0 && dave_fd_isset(&write_set, fd)) {
      ev |= DAVEOS_POLLOUT;
    }
    if (except_uaddr != 0 && dave_fd_isset(&except_set, fd)) {
      ev |= DAVEOS_POLLERR;
    }
    if (ev != 0) {
      n++;
    }
  }

  DavePollFd* local = nullptr;
  PollWaiter* waiters = nullptr;
  if (n > 0) {
    local = new (std::nothrow) DavePollFd[n];
    waiters = new (std::nothrow) PollWaiter[n];
    if (local == nullptr || waiters == nullptr) {
      delete[] local;
      delete[] waiters;
      return kerr_t<int>(KError::Nomem);
    }
  }
  unsigned filled = 0;
  for (int fd = 0; fd < nfds; fd++) {
    uint16_t ev = 0;
    if (read_uaddr != 0 && dave_fd_isset(&read_set, fd)) {
      ev |= DAVEOS_POLLIN;
    }
    if (write_uaddr != 0 && dave_fd_isset(&write_set, fd)) {
      ev |= DAVEOS_POLLOUT;
    }
    if (except_uaddr != 0 && dave_fd_isset(&except_set, fd)) {
      ev |= DAVEOS_POLLERR;
    }
    if (ev == 0) {
      continue;
    }
    local[filled].fd = fd;
    local[filled].events = static_cast<int16_t>(ev);
    local[filled].revents = 0;
    filled++;
  }

  const bool wait_forever = timeout_ms < 0;
  uint32_t deadline = 0;
  if (!wait_forever && timeout_ms > 0) {
    uint32_t ticks_wait =
        static_cast<uint32_t>((timeout_ms + static_cast<int>(k_ms_per_tick) - 1) /
                              static_cast<int>(k_ms_per_tick));
    if (ticks_wait == 0) {
      ticks_wait = 1;
    }
    deadline = scheduler.ticks + ticks_wait;
  }

  int nready = 0;
  for (;;) {
    nready = poll_once(local, filled);
    if (nready > 0 || timeout_ms == 0) {
      break;
    }
    if (!wait_forever && scheduler.ticks >= deadline) {
      nready = 0;
      break;
    }
    if (Process::has_actionable_signal()) {
      delete[] local;
      delete[] waiters;
      return kerr_t<int>(KError::Intr);
    }

    File** pinned = filled > 0 ? new (std::nothrow) File*[filled] : nullptr;
    if (filled > 0 && pinned == nullptr) {
      delete[] local;
      delete[] waiters;
      return kerr_t<int>(KError::Nomem);
    }
    for (unsigned i = 0; i < filled; i++) {
      waiters[i] = PollWaiter{};
      waiters[i].thread = scheduler.current;
      pinned[i] = get(local[i].fd);
      if (pinned[i]) {
        pinned[i]->ref_poll_pin();
        pinned[i]->poll_subscribe(waiters[i]);
      }
    }
    nready = poll_once(local, filled);
    if (nready == 0 && !any_waiter_signaled(waiters, filled)) {
      poll_park(waiters, filled, deadline, wait_forever);
    }
    drop_poll_pins(pinned, waiters, filled);
    if (nready > 0) break;
    if (poll_interrupted()) {
      delete[] local;
      delete[] waiters;
      return kerr_t<int>(KError::Intr);
    }
  }

  DaveFdSet out_read{};
  DaveFdSet out_write{};
  DaveFdSet out_except{};
  dave_fd_zero(&out_read);
  dave_fd_zero(&out_write);
  dave_fd_zero(&out_except);
  int count = 0;
  for (unsigned i = 0; i < filled; i++) {
    uint16_t rev = static_cast<uint16_t>(local[i].revents);
    if (rev == 0) {
      continue;
    }
    if ((rev & (DAVEOS_POLLIN | DAVEOS_POLLHUP | DAVEOS_POLLNVAL)) != 0) {
      dave_fd_set(&out_read, local[i].fd);
      count++;
    }
    if ((rev & DAVEOS_POLLOUT) != 0) {
      dave_fd_set(&out_write, local[i].fd);
      count++;
    }
    if ((rev & (DAVEOS_POLLERR | DAVEOS_POLLNVAL)) != 0) {
      dave_fd_set(&out_except, local[i].fd);
      count++;
    }
  }

  delete[] local;
  delete[] waiters;

  if (read_uaddr != 0 &&
      !UAccess::copyout(read_uaddr, &out_read, sizeof(out_read))) {
    return kerr_t<int>(KError::Fault);
  }
  if (write_uaddr != 0 &&
      !UAccess::copyout(write_uaddr, &out_write, sizeof(out_write))) {
    return kerr_t<int>(KError::Fault);
  }
  if (except_uaddr != 0 &&
      !UAccess::copyout(except_uaddr, &out_except, sizeof(out_except))) {
    return kerr_t<int>(KError::Fault);
  }
  return nready > 0 ? count : 0;
}

KResult<int> FdTable::epoll_create1(uint32_t flags) {
  /* Linux EPOLL_CLOEXEC is 02000000 octal (0x80000). */
  constexpr uint32_t k_epoll_cloexec = 0x80000u;
  if ((flags & ~k_epoll_cloexec) != 0) {
    return kerr_t<int>(KError::Inval);
  }
  auto owned = Epoll::create();
  if (!owned) {
    return kerr_t<int>(KError::Nomem);
  }
  auto f = File::open_epoll(std::move(owned));
  if (!f) {
    return kerr_t<int>(KError::Nomem);
  }
  int fd = alloc_fd();
  if (fd < 0) {
    f.reset();
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd)] = std::move(f);
  if ((flags & k_epoll_cloexec) != 0) {
    cloexec_set(static_cast<size_t>(fd), true);
  }
  return fd;
}

KStatus FdTable::epoll_ctl(int epfd, int op, int fd, uintptr_t event_uaddr) {
  /* Pin both files across the user copyin: epoll tracks files by raw
   * pointer, so the target must stay alive until add/mod/del registers
   * or removes its watch. */
  KRefPtr<File> epfile = get_ref(epfd);
  Epoll* ep = epfile ? epfile->epoll() : nullptr;
  if (ep == nullptr) {
    return kerr(KError::Inval);
  }
  KRefPtr<File> target_ref = get_ref(fd);
  File* target = target_ref.get();
  if (target == nullptr || target->epoll() != nullptr) {
    return kerr(KError::Inval); /* no nesting / bad fd */
  }

  if (op == DAVEOS_EPOLL_CTL_DEL) {
    return ep->del(target, fd);
  }

  if (event_uaddr == 0) {
    return kerr(KError::Inval);
  }
  DaveEpollEvent ev{};
  if (!UAccess::copyin(&ev, event_uaddr, sizeof(ev))) {
    return kerr(KError::Fault);
  }

  if (op == DAVEOS_EPOLL_CTL_ADD) {
    return ep->add(target, fd, ev.events, ev.data);
  }
  if (op == DAVEOS_EPOLL_CTL_MOD) {
    return ep->mod(target, fd, ev.events, ev.data);
  }
  return kerr(KError::Inval);
}

KResult<int> FdTable::adopt_file(File* file) {
  int fd = alloc_fd();
  if (fd < 0) {
    file->put();
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd)] = KRefPtr<File>::adopt(file);
  return fd;
}

KResult<int> FdTable::share_file(File* file, bool cloexec) {
  int fd = alloc_fd();
  if (fd < 0) {
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd)] = KRefPtr<File>::share(file);
  if (cloexec) {
    cloexec_set(static_cast<size_t>(fd), true);
  } else {
    cloexec_clear(static_cast<size_t>(fd));
  }
  return fd;
}

KStatus FdTable::sendfd(int pipe_fd, int fd) {
  KRefPtr<File> pipe_file = get_ref(pipe_fd);
  KRefPtr<File> payload = get_ref(fd);
  if (!pipe_file || pipe_file->pipe() == nullptr ||
      !pipe_file->pipe_write_end() || !payload) {
    return kerr(KError::Inval);
  }
  return pipe_file->pipe()->send_file(*payload);
}

KResult<int> FdTable::recvfd(int pipe_fd) {
  KRefPtr<File> pipe_file = get_ref(pipe_fd);
  if (!pipe_file || pipe_file->pipe() == nullptr ||
      pipe_file->pipe_write_end()) {
    return kerr_t<int>(KError::Inval);
  }
  auto got = pipe_file->pipe()->recv_file();
  if (!got) {
    if (got.error() == KError::NotFound) {
      return kerr_t<int>(KError::NotFound);
    }
    return kerr_t<int>(got.error());
  }
  return adopt_file(*got);
}

KResult<int> FdTable::epoll_wait(int epfd, uintptr_t events_uaddr, int maxevents,
                                 int timeout_ms) {
  KRefPtr<File> epfile = get_ref(epfd);
  Epoll* ep = epfile ? epfile->epoll() : nullptr;
  if (ep == nullptr || maxevents <= 0 || maxevents > DAVEOS_EPOLL_EVENT_MAX ||
      events_uaddr == 0) {
    return kerr_t<int>(KError::Inval);
  }

  auto* local = new (std::nothrow) DaveEpollEvent[static_cast<size_t>(maxevents)];
  if (local == nullptr) {
    return kerr_t<int>(KError::Nomem);
  }
  std::unique_ptr<DaveEpollEvent[]> local_owner(local);

  const bool wait_forever = timeout_ms < 0;
  uint32_t deadline = 0;
  if (!wait_forever && timeout_ms > 0) {
    uint32_t ticks_wait =
        static_cast<uint32_t>((timeout_ms + static_cast<int>(k_ms_per_tick) - 1) /
                              static_cast<int>(k_ms_per_tick));
    if (ticks_wait == 0) {
      ticks_wait = 1;
    }
    deadline = scheduler.ticks + ticks_wait;
  }

  for (;;) {
    int n = ep->gather(local, maxevents);
    if (n > 0 || timeout_ms == 0) {
      if (n > 0 &&
          !UAccess::copyout(events_uaddr, local,
                            static_cast<size_t>(n) * sizeof(DaveEpollEvent))) {
        return kerr_t<int>(KError::Fault);
      }
      return n;
    }
    if (!wait_forever && scheduler.ticks >= deadline) {
      return 0;
    }
    if (Process::has_actionable_signal()) {
      return kerr_t<int>(KError::Intr);
    }

    /*
     * Snapshot the interest list and subscribe to those File*s. Walking
     * items_ again at unsubscribe time left dangling stack waiters when
     * another thread ran epoll_ctl, and EventFd::write then panicked in
     * PollWaitQueue::wake_all.
     */
    size_t cap = ep->nitems();
    PollWaiter* waiters = nullptr;
    File** files = nullptr;
    std::unique_ptr<PollWaiter[]> waiters_owner;
    std::unique_ptr<File*[]> files_owner;
    size_t nsub = 0;
    for (;;) {
      /* One extra waiter so epoll_ctl can wake this sleeper. */
      waiters = new (std::nothrow) PollWaiter[cap + 1];
      files = cap > 0 ? new (std::nothrow) File*[cap] : nullptr;
      if (waiters == nullptr || (cap > 0 && files == nullptr)) {
        delete[] waiters;
        delete[] files;
        return kerr_t<int>(KError::Nomem);
      }
      waiters_owner.reset(waiters);
      files_owner.reset(files);
      nsub = cap > 0 ? ep->snapshot_files(files, cap) : 0;
      if (nsub <= cap) {
        break;
      }
      for (size_t i = 0; i < cap; i++) {
        if (files[i] != nullptr) {
          files[i]->put_poll_pin();
        }
      }
      cap = nsub;
      waiters_owner.reset();
      files_owner.reset();
    }
    ep->ctl_subscribe(waiters[nsub]);
    if (nsub > 0) {
      ep->poll_subscribe_snapshot(waiters, files, nsub);
    }
    n = ep->gather(local, maxevents);
    auto drop_wait = [&]() {
      if (nsub > 0) {
        ep->poll_unsubscribe_snapshot(waiters, files, nsub);
        for (size_t i = 0; i < nsub; i++) {
          if (files[i] != nullptr) {
            files[i]->put_poll_pin();
            files[i] = nullptr;
          }
        }
      }
      ep->ctl_unsubscribe(waiters[nsub]);
    };
    if (n > 0) {
      drop_wait();
      if (!UAccess::copyout(events_uaddr, local,
                            static_cast<size_t>(n) * sizeof(DaveEpollEvent))) {
        return kerr_t<int>(KError::Fault);
      }
      return n;
    }
    if (!any_waiter_signaled(waiters, nsub + 1)) {
      poll_park(waiters, nsub + 1, deadline, wait_forever);
    }
    drop_wait();
    if (poll_interrupted()) {
      return kerr_t<int>(KError::Intr);
    }
  }
}

namespace {

// Socket credentials are stored as kernel IDs. Translate at receipt, since
// either endpoint can cross a namespace boundary after the socket is opened.
DaveosUcred visible_cred(const SocketCredentials& cred) {
  if (!cred.pid) return {0, cred.uid, cred.gid};
  return {cred.visible_pid(), Ns::map_uid_out(Process::current, cred.uid),
          Ns::map_gid_out(Process::current, cred.gid)};
}

KStatus copy_unix_addr(uintptr_t addr_uaddr, uint32_t addrlen, UnixAddr& out) {
  if (addrlen < sizeof(uint16_t) + 1) {
    return kerr(KError::Inval);
  }
  out = UnixAddr{};
  uint16_t family = 0;
  if (!UAccess::copyin(&family, addr_uaddr, sizeof(family))) {
    return kerr(KError::Fault);
  }
  if (family != static_cast<uint16_t>(DAVEOS_AF_UNIX)) {
    return kerr(KError::Inval);
  }
  size_t path_bytes = addrlen - sizeof(uint16_t);
  if (path_bytes > DAVEOS_UNIX_PATH_MAX) {
    path_bytes = DAVEOS_UNIX_PATH_MAX;
  }
  char raw[DAVEOS_UNIX_PATH_MAX];
  memset(raw, 0, sizeof(raw));
  if (path_bytes > 0 &&
      !UAccess::copyin(raw, addr_uaddr + sizeof(uint16_t), path_bytes)) {
    return kerr(KError::Fault);
  }
  if (path_bytes > 0 && raw[0] == '\0') {
    /* Abstract: sun_path[0]==NUL; name is the following bytes. */
    size_t n = path_bytes > 0 ? path_bytes - 1 : 0;
    if (n == 0 || n >= DAVEOS_UNIX_PATH_MAX) {
      return kerr(KError::Inval);
    }
    out.abstract = true;
    memcpy(out.bytes, raw + 1, n);
    out.len = n;
    return kok();
  }
  size_t n = 0;
  while (n < path_bytes && raw[n] != '\0') {
    n++;
  }
  if (n == 0 || n >= DAVEOS_UNIX_PATH_MAX) {
    return kerr(KError::Inval);
  }
  memcpy(out.bytes, raw, n);
  out.len = n;
  out.abstract = false;
  return kok();
}

uint16_t swap16(uint16_t v) {
  return static_cast<uint16_t>((v << 8) | (v >> 8));
}

uint32_t swap32(uint32_t v) {
  return ((v & 0xffu) << 24) | ((v & 0xff00u) << 8) |
         ((v >> 8) & 0xff00u) | (v >> 24);
}

/* Guest sockaddr_in (network-order port/addr). */
struct GuestSockaddrIn {
  uint16_t sin_family;
  uint16_t sin_port;
  uint32_t sin_addr;
  uint8_t sin_zero[8];
};

/* Guest sockaddr_in6. 28 bytes, matching libc. */
struct GuestSockaddrIn6 {
  uint16_t sin6_family;
  uint16_t sin6_port;
  uint32_t sin6_flowinfo;
  uint8_t sin6_addr[16];
  uint32_t sin6_scope_id;
};

/* Guest sockaddr_ll. 20 bytes, matching libc. */
struct GuestSockaddrLl {
  uint16_t sll_family;
  uint16_t sll_protocol;
  int32_t sll_ifindex;
  uint16_t sll_hatype;
  uint8_t sll_pkttype;
  uint8_t sll_halen;
  uint8_t sll_addr[8];
};

uint16_t packet_proto_from_socket(int protocol) {
  uint16_t const raw = static_cast<uint16_t>(protocol);
  if (raw == 0 || raw == DAVEOS_ETH_P_ALL) {
    return DAVEOS_ETH_P_ALL;
  }
  uint16_t const swapped =
      static_cast<uint16_t>((raw >> 8) | static_cast<uint16_t>(raw << 8));
  if (swapped == DAVEOS_ETH_P_ALL) {
    return DAVEOS_ETH_P_ALL;
  }
  return swapped;
}

KStatus copy_ll_addr(uintptr_t addr_uaddr, uint32_t addrlen, PacketAddr& out) {
  if (addrlen < 8) {
    return kerr(KError::Inval);
  }
  GuestSockaddrLl raw{};
  size_t const n =
      addrlen < sizeof(raw) ? static_cast<size_t>(addrlen) : sizeof(raw);
  if (!UAccess::copyin(&raw, addr_uaddr, n)) {
    return kerr(KError::Fault);
  }
  if (raw.sll_family != static_cast<uint16_t>(DAVEOS_AF_PACKET) &&
      raw.sll_family != 0) {
    return kerr(KError::Inval);
  }
  out.ifindex = raw.sll_ifindex;
  out.protocol = packet_proto_from_socket(raw.sll_protocol);
  return kok();
}

KStatus copyout_ll_addr(uintptr_t addr_uaddr, uintptr_t addrlen_uaddr,
                        const PacketAddr& addr) {
  GuestSockaddrLl raw{};
  raw.sll_family = static_cast<uint16_t>(DAVEOS_AF_PACKET);
  raw.sll_protocol = addr.protocol;
  raw.sll_ifindex = addr.ifindex;
  uint32_t alen = 0;
  if (!UAccess::copyin(&alen, addrlen_uaddr, sizeof(alen))) {
    return kerr(KError::Fault);
  }
  uint32_t const n = alen < sizeof(raw) ? alen : static_cast<uint32_t>(sizeof(raw));
  if (n > 0 && !UAccess::copyout(addr_uaddr, &raw, n)) {
    return kerr(KError::Fault);
  }
  uint32_t out_len = sizeof(raw);
  if (!UAccess::copyout(addrlen_uaddr, &out_len, sizeof(out_len))) {
    return kerr(KError::Fault);
  }
  return kok();
}

KStatus copy_inet_addr(uintptr_t addr_uaddr, uint32_t addrlen, InetAddr& out) {
  if (addrlen < sizeof(uint16_t)) {
    return kerr(KError::Inval);
  }
  uint16_t family = 0;
  if (!UAccess::copyin(&family, addr_uaddr, sizeof(family))) {
    return kerr(KError::Fault);
  }
  if (family == static_cast<uint16_t>(DAVEOS_AF_INET6)) {
    if (addrlen < DAVEOS_SOCKADDR_IN6_LEN) {
      return kerr(KError::Inval);
    }
    GuestSockaddrIn6 raw{};
    if (!UAccess::copyin(&raw, addr_uaddr, sizeof(raw))) {
      return kerr(KError::Fault);
    }
    out = {};
    out.family = DAVEOS_AF_INET6;
    out.port = swap16(raw.sin6_port);
    memcpy(out.addr6, raw.sin6_addr, 16);
    return kok();
  }
  if (addrlen < DAVEOS_SOCKADDR_IN_LEN) {
    return kerr(KError::Inval);
  }
  GuestSockaddrIn raw{};
  if (!UAccess::copyin(&raw, addr_uaddr, sizeof(raw))) {
    return kerr(KError::Fault);
  }
  if (raw.sin_family != static_cast<uint16_t>(DAVEOS_AF_INET)) {
    return kerr(KError::Inval);
  }
  out = {};
  out.family = DAVEOS_AF_INET;
  out.port = swap16(raw.sin_port);
  out.addr = swap32(raw.sin_addr);
  return kok();
}

struct GuestSockaddrNl {
  uint16_t nl_family;
  uint16_t nl_pad;
  uint32_t nl_pid;
  uint32_t nl_groups;
};

KStatus copy_nl_addr(uintptr_t addr_uaddr, uint32_t addrlen, NlAddr& out) {
  if (addrlen < DAVEOS_NL_ADDR_LEN) {
    return kerr(KError::Inval);
  }
  GuestSockaddrNl raw{};
  if (!UAccess::copyin(&raw, addr_uaddr, sizeof(raw))) {
    return kerr(KError::Fault);
  }
  if (raw.nl_family != static_cast<uint16_t>(DAVEOS_AF_NETLINK)) {
    return kerr(KError::Inval);
  }
  out.port = raw.nl_pid;
  out.groups = raw.nl_groups;
  return kok();
}

KStatus copyout_nl_addr(uintptr_t addr_uaddr, uintptr_t addrlen_uaddr,
                        const NlAddr& addr) {
  if (addr_uaddr == 0 || addrlen_uaddr == 0) {
    return kok();
  }
  uint32_t cap = 0;
  if (!UAccess::copyin(&cap, addrlen_uaddr, sizeof(cap))) {
    return kerr(KError::Fault);
  }
  if (cap < DAVEOS_NL_ADDR_LEN) {
    return kerr(KError::Inval);
  }
  GuestSockaddrNl raw{};
  raw.nl_family = static_cast<uint16_t>(DAVEOS_AF_NETLINK);
  raw.nl_pid = addr.port;
  raw.nl_groups = addr.groups;
  if (!UAccess::copyout(addr_uaddr, &raw, sizeof(raw))) {
    return kerr(KError::Fault);
  }
  uint32_t want = DAVEOS_NL_ADDR_LEN;
  if (!UAccess::copyout(addrlen_uaddr, &want, sizeof(want))) {
    return kerr(KError::Fault);
  }
  return kok();
}

KStatus copyout_inet_addr(uintptr_t addr_uaddr, uintptr_t addrlen_uaddr,
                          const InetAddr& addr) {
  if (addr_uaddr == 0 || addrlen_uaddr == 0) {
    return kok();
  }
  uint32_t cap = 0;
  if (!UAccess::copyin(&cap, addrlen_uaddr, sizeof(cap))) {
    return kerr(KError::Fault);
  }
  if (addr.family == DAVEOS_AF_INET6) {
    if (cap < DAVEOS_SOCKADDR_IN6_LEN) {
      return kerr(KError::Inval);
    }
    GuestSockaddrIn6 raw{};
    raw.sin6_family = static_cast<uint16_t>(DAVEOS_AF_INET6);
    raw.sin6_port = swap16(addr.port);
    memcpy(raw.sin6_addr, addr.addr6, 16);
    if (!UAccess::copyout(addr_uaddr, &raw, sizeof(raw))) {
      return kerr(KError::Fault);
    }
    uint32_t want6 = DAVEOS_SOCKADDR_IN6_LEN;
    if (!UAccess::copyout(addrlen_uaddr, &want6, sizeof(want6))) {
      return kerr(KError::Fault);
    }
    return kok();
  }
  if (cap < DAVEOS_SOCKADDR_IN_LEN) {
    return kerr(KError::Inval);
  }
  GuestSockaddrIn raw{};
  raw.sin_family = static_cast<uint16_t>(DAVEOS_AF_INET);
  raw.sin_port = swap16(addr.port);
  raw.sin_addr = swap32(addr.addr);
  if (!UAccess::copyout(addr_uaddr, &raw, sizeof(raw))) {
    return kerr(KError::Fault);
  }
  uint32_t want = DAVEOS_SOCKADDR_IN_LEN;
  if (!UAccess::copyout(addrlen_uaddr, &want, sizeof(want))) {
    return kerr(KError::Fault);
  }
  return kok();
}

KStatus copyout_unix_addr(uintptr_t addr_uaddr, uintptr_t addrlen_uaddr,
                          const UnixAddr& addr) {
  if (addr_uaddr == 0 || addrlen_uaddr == 0) {
    return kok();
  }
  uint32_t cap = 0;
  if (!UAccess::copyin(&cap, addrlen_uaddr, sizeof(cap))) {
    return kerr(KError::Fault);
  }
  if (cap < sizeof(uint16_t)) {
    return kerr(KError::Inval);
  }
  uint16_t family = static_cast<uint16_t>(DAVEOS_AF_UNIX);
  char raw[DAVEOS_UNIX_PATH_MAX]{};
  size_t path_bytes = 0;
  if (addr.abstract) {
    if (addr.len + 1 > DAVEOS_UNIX_PATH_MAX) {
      return kerr(KError::Inval);
    }
    raw[0] = '\0';
    memcpy(raw + 1, addr.bytes, addr.len);
    path_bytes = addr.len + 1;
  } else if (addr.len != 0) {
    if (addr.len + 1 > DAVEOS_UNIX_PATH_MAX) {
      return kerr(KError::Inval);
    }
    memcpy(raw, addr.bytes, addr.len);
    raw[addr.len] = '\0';
    path_bytes = addr.len + 1;
  }
  uint32_t want =
      static_cast<uint32_t>(sizeof(uint16_t) + path_bytes);
  uint32_t copy_paths =
      path_bytes > (cap - sizeof(uint16_t)) ? (cap - sizeof(uint16_t))
                                            : static_cast<uint32_t>(path_bytes);
  if (!UAccess::copyout(addr_uaddr, &family, sizeof(family))) {
    return kerr(KError::Fault);
  }
  if (copy_paths > 0 &&
      !UAccess::copyout(addr_uaddr + sizeof(uint16_t), raw, copy_paths)) {
    return kerr(KError::Fault);
  }
  if (!UAccess::copyout(addrlen_uaddr, &want, sizeof(want))) {
    return kerr(KError::Fault);
  }
  return kok();
}

/* Guest msghdr (LP64) — matches libc/include/sys/socket.h. */
struct GuestMsghdr {
  uint64_t msg_name;
  uint32_t msg_namelen;
  int32_t msg_pad;
  uint64_t msg_iov;
  uint64_t msg_iovlen;
  uint64_t msg_control;
  uint64_t msg_controllen;
  int32_t msg_flags;
};

struct GuestIovec {
  uint64_t iov_base;
  uint64_t iov_len;
};

struct GuestCmsghdr {
  uint64_t cmsg_len;
  int32_t cmsg_level;
  int32_t cmsg_type;
};

}  // namespace

KResult<int> FdTable::socket_create(int domain, int type, int protocol) {
  // Route netlink and packet sockets currently expose only host interfaces.
  if ((domain == DAVEOS_AF_NETLINK || domain == DAVEOS_AF_PACKET) &&
      Ns::current_net() != Ns::init_net()) {
    return kerr_t<int>(KError::Perm);
  }
  if (domain == DAVEOS_AF_INET || domain == DAVEOS_AF_INET6) {
    if (type == DAVEOS_SOCK_DGRAM &&
        (protocol == 0 || protocol == 17 /* IPPROTO_UDP */)) {
#if DAVEOS_CONFIG_SVC_UDP
      auto sock = service_net_socket(domain, type, protocol);
      if (!sock) return kerr_t<int>(sock.error());
      auto f = File::open_inet(std::move(*sock));
#else
      auto sock = UdpSock::create();
      if (!sock) {
        return kerr_t<int>(KError::Nomem);
      }
      sock->set_family(domain);
      auto f = File::open_udp(std::move(sock));
#endif
      if (!f) {
        return kerr_t<int>(KError::Nomem);
      }
      int fd = alloc_fd();
      if (fd < 0) {
        return kerr_t<int>(KError::Nomem);
      }
      fds_[static_cast<size_t>(fd)] = std::move(f);
      return fd;
    }
    if (type == DAVEOS_SOCK_STREAM &&
        (protocol == 0 || protocol == 6 /* IPPROTO_TCP */)) {
#if DAVEOS_CONFIG_SVC_TCP
      auto sock = service_net_socket(domain, type, protocol);
      if (!sock) return kerr_t<int>(sock.error());
      auto f = File::open_inet(std::move(*sock));
#else
      auto sock = TcpSock::create();
      if (!sock) {
        return kerr_t<int>(KError::Nomem);
      }
      sock->set_family(domain);
      auto f = File::open_tcp(std::move(sock));
#endif
      if (!f) {
        return kerr_t<int>(KError::Nomem);
      }
      int fd = alloc_fd();
      if (fd < 0) {
        return kerr_t<int>(KError::Nomem);
      }
      fds_[static_cast<size_t>(fd)] = std::move(f);
      return fd;
    }
    return kerr_t<int>(KError::Inval);
  }
  if (domain == DAVEOS_AF_NETLINK) {
    if (type != DAVEOS_SOCK_DGRAM && type != DAVEOS_SOCK_RAW) {
      return kerr_t<int>(KError::Inval);
    }
    if (protocol != DAVEOS_NETLINK_ROUTE) {
      return kerr_t<int>(KError::Inval);
    }
    auto sock = NlSock::create(protocol);
    if (!sock) {
      return kerr_t<int>(KError::Nomem);
    }
    auto f = File::open_nl(std::move(sock));
    if (!f) {
      return kerr_t<int>(KError::Nomem);
    }
    int fd = alloc_fd();
    if (fd < 0) {
      return kerr_t<int>(KError::Nomem);
    }
    fds_[static_cast<size_t>(fd)] = std::move(f);
    return fd;
  }
  if (domain == DAVEOS_AF_PACKET) {
    if (type != DAVEOS_SOCK_RAW && type != DAVEOS_SOCK_DGRAM) {
      return kerr_t<int>(KError::Inval);
    }
    if (Process::current == nullptr || Process::current->euid() != 0) {
      return kerr_t<int>(KError::Perm);
    }
    auto sock = PacketSock::create(packet_proto_from_socket(protocol));
    if (!sock) {
      return kerr_t<int>(KError::Nomem);
    }
    auto f = File::open_packet(std::move(sock));
    if (!f) {
      return kerr_t<int>(KError::Nomem);
    }
    int fd = alloc_fd();
    if (fd < 0) {
      return kerr_t<int>(KError::Nomem);
    }
    fds_[static_cast<size_t>(fd)] = std::move(f);
    return fd;
  }
  if (domain != DAVEOS_AF_UNIX || protocol != 0) {
    return kerr_t<int>(KError::Inval);
  }
  UnixSock::Kind kind;
  if (type == DAVEOS_SOCK_STREAM) {
    kind = UnixSock::Kind::Stream;
  } else if (type == DAVEOS_SOCK_DGRAM) {
    kind = UnixSock::Kind::Dgram;
  } else if (type == DAVEOS_SOCK_SEQPACKET) {
    kind = UnixSock::Kind::Seqpacket;
  } else {
    return kerr_t<int>(KError::Inval);
  }
  auto sock = UnixSock::create(kind);
  if (!sock) {
    return kerr_t<int>(KError::Nomem);
  }
  auto f = File::open_unix(std::move(sock));
  if (!f) {
    return kerr_t<int>(KError::Nomem);
  }
  int fd = alloc_fd();
  if (fd < 0) {
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd)] = std::move(f);
  return fd;
}

KResult<int> FdTable::socket(int domain, int type, int protocol) {
  /* SOCK_NONBLOCK / SOCK_CLOEXEC are carried in the type argument. */
  auto r = socket_create(domain, type & kSOCK_TYPE_MASK, protocol);
  if (r) {
    apply_open_flags(*r, type & (kOPEN_NONBLOCK | kOPEN_CLOEXEC));
  }
  return r;
}

void FdTable::apply_open_flags(int fd, int oflags) {
  File* f = get(fd);
  if (f != nullptr && (oflags & kOPEN_NONBLOCK) != 0) {
    f->set_status_flags(f->status_flags() | kOPEN_NONBLOCK);
  }
  if ((oflags & kOPEN_CLOEXEC) != 0) {
    cloexec_set(static_cast<size_t>(fd), true);
  }
}

KResult<int> FdTable::socketpair(int domain, int type, int protocol,
                                 uintptr_t fds_uaddr) {
  const int sock_flags = type & (kOPEN_NONBLOCK | kOPEN_CLOEXEC);
  type &= kSOCK_TYPE_MASK;
  if (domain != DAVEOS_AF_UNIX || protocol != 0) {
    return kerr_t<int>(KError::Inval);
  }
  std::unique_ptr<UnixSock> a;
  std::unique_ptr<UnixSock> b;
  KStatus st = kok();
  if (type == DAVEOS_SOCK_STREAM) {
    st = UnixSock::make_stream_pair(&a, &b);
  } else if (type == DAVEOS_SOCK_DGRAM) {
    st = UnixSock::make_dgram_pair(&a, &b);
  } else if (type == DAVEOS_SOCK_SEQPACKET) {
    st = UnixSock::make_seqpacket_pair(&a, &b);
  } else {
    return kerr_t<int>(KError::Inval);
  }
  if (!st) {
    return kerr_t<int>(st.error());
  }
  auto fa = File::open_unix(std::move(a));
  auto fb = File::open_unix(std::move(b));
  if (!fa || !fb) {
    return kerr_t<int>(KError::Nomem);
  }
  int fd0 = alloc_fd();
  if (fd0 < 0) {
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd0)] = std::move(fa);
  int fd1 = alloc_fd();
  if (fd1 < 0) {
    fds_[static_cast<size_t>(fd0)].reset();
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd1)] = std::move(fb);
  apply_open_flags(fd0, sock_flags);
  apply_open_flags(fd1, sock_flags);
  int32_t out[2] = {fd0, fd1};
  if (!UAccess::copyout(fds_uaddr, out, sizeof(out))) {
    fds_[static_cast<size_t>(fd0)].reset();
    fds_[static_cast<size_t>(fd1)].reset();
    return kerr_t<int>(KError::Fault);
  }
  return 0;
}

KStatus FdTable::bind(int fd, uintptr_t addr_uaddr, uint32_t addrlen) {
  auto f = get_ref(fd);
  if (!f) {
    return kerr(KError::Inval);
  }
  if (NlSock* nl = f->nl_sock(); nl != nullptr) {
    NlAddr addr{};
    if (auto st = copy_nl_addr(addr_uaddr, addrlen, addr); !st) {
      return st;
    }
    return nl->bind_port(addr.port, addr.groups);
  }
  if (PacketSock* ps = f->packet_sock(); ps != nullptr) {
    PacketAddr addr{};
    if (auto st = copy_ll_addr(addr_uaddr, addrlen, addr); !st) {
      return st;
    }
    return ps->bind(addr);
  }
  if (InetSocketBackend* inet = f->inet_sock(); inet != nullptr) {
    InetAddr addr{};
    if (auto st = copy_inet_addr(addr_uaddr, addrlen, addr); !st) {
      return st;
    }
    return inet->bind(addr);
  }
  UnixSock* sock = f->unix_sock();
  if (sock == nullptr) {
    return kerr(KError::Inval);
  }
  UnixAddr addr{};
  if (auto st = copy_unix_addr(addr_uaddr, addrlen, addr); !st) {
    return st;
  }
  return sock->bind(addr);
}

KStatus FdTable::listen(int fd, int backlog) {
  auto f = get_ref(fd);
  if (!f) {
    return kerr(KError::Inval);
  }
  if (InetSocketBackend* inet = f->inet_sock(); inet != nullptr) {
    return inet->listen(backlog);
  }
  UnixSock* sock = f->unix_sock();
  if (sock == nullptr) {
    return kerr(KError::Inval);
  }
  return sock->listen(backlog);
}

KResult<int> FdTable::accept(int fd, uintptr_t addr_uaddr,
                             uintptr_t addrlen_uaddr) {
  return accept4(fd, addr_uaddr, addrlen_uaddr, 0);
}

KResult<int> FdTable::accept4(int fd, uintptr_t addr_uaddr,
                              uintptr_t addrlen_uaddr, int flags) {
  constexpr int kSockFlags = kOPEN_NONBLOCK | kOPEN_CLOEXEC;
  if ((flags & ~kSockFlags) != 0) {
    return kerr_t<int>(KError::Inval);
  }
  KRefPtr<File> f = get_ref(fd);
  if (!f) {
    return kerr_t<int>(KError::Inval);
  }
  if (InetSocketBackend* inet = f->inet_sock(); inet != nullptr) {
    auto peer = inet->accept_inet();
    if (!peer) {
      return kerr_t<int>(peer.error());
    }
    InetAddr peer_addr{};
    (void)(*peer)->get_peer_addr(peer_addr);
    if (auto st = copyout_inet_addr(addr_uaddr, addrlen_uaddr, peer_addr);
        !st) {
      return kerr_t<int>(st.error());
    }
    auto nf = File::open_inet(std::move(*peer));
    if (!nf) {
      return kerr_t<int>(KError::Nomem);
    }
    int nfd = alloc_fd();
    if (nfd < 0) {
      return kerr_t<int>(KError::Nomem);
    }
    fds_[static_cast<size_t>(nfd)] = std::move(nf);
    apply_open_flags(nfd, flags);
    return nfd;
  }
  UnixSock* sock = f->unix_sock();
  if (sock == nullptr || sock->state() != UnixSock::State::Listening) {
    return kerr_t<int>(KError::Inval);
  }
  const uint64_t listener_id = sock->listen()->id();
  auto peer = sock->listen()->accept();
  while (kis_block(peer)) {
    /* Last-close must wake us, and a killed thread can lose its kernel
     * stack without unwinding it. Hold no reference over thread_wait_io.
     * A recycled fd (even one reusing the same address) is not our queue. */
    f.reset();
    const int64_t result = thread_wait_io();
    if (result == -DAVEOS_EAGAIN) {
      return kerr_t<int>(KError::Again);
    }
    if (result < 0) {
      return kerr_t<int>(result == -DAVEOS_EINVAL ? KError::Inval : KError::Intr);
    }
    f = get_ref(fd);
    sock = f ? f->unix_sock() : nullptr;
    if (!sock || !sock->listen() || sock->listen()->id() != listener_id) {
      return kerr_t<int>(KError::Badf);
    }
    peer = sock->listen()->accept();
  }
  if (!peer) {
    return kerr_t<int>(peer.error());
  }
  if (auto st = copyout_unix_addr(addr_uaddr, addrlen_uaddr,
                                  (*peer)->peer_addr());
      !st) {
    return kerr_t<int>(st.error());
  }
  auto nf = File::open_unix(std::move(*peer));
  if (!nf) {
    return kerr_t<int>(KError::Nomem);
  }
  int nfd = alloc_fd();
  if (nfd < 0) {
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(nfd)] = std::move(nf);
  apply_open_flags(nfd, flags);
  return nfd;
}

KStatus FdTable::connect(int fd, uintptr_t addr_uaddr, uint32_t addrlen) {
  KRefPtr<File> f = get_ref(fd);
  if (!f) {
    return kerr(KError::Inval);
  }
  if (NlSock* nl = f->nl_sock(); nl != nullptr) {
    NlAddr addr{};
    if (auto st = copy_nl_addr(addr_uaddr, addrlen, addr); !st) {
      return st;
    }
    return nl->connect_port(addr.port, addr.groups);
  }
  if (InetSocketBackend* inet = f->inet_sock(); inet != nullptr) {
    InetAddr addr{};
    if (auto st = copy_inet_addr(addr_uaddr, addrlen, addr); !st) {
      return st;
    }
    return inet->connect(addr);
  }
  UnixSock* sock = f->unix_sock();
  if (sock == nullptr) {
    return kerr(KError::Inval);
  }
  UnixAddr addr{};
  if (auto st = copy_unix_addr(addr_uaddr, addrlen, addr); !st) {
    return st;
  }
  return sock->connect(addr);
}

KResult<int64_t> FdTable::send(int fd, uintptr_t buf, size_t len, int flags) {
  (void)flags;
  auto f = get_ref(fd);
  if (!f) return kerr_t<int64_t>(KError::Badf);
  // Unlike a zero-byte file write, send() must emit an empty datagram.
  if (auto* inet = f->inet_sock(); inet && inet->sock_type() == DAVEOS_SOCK_DGRAM)
    return inet->write(buf, len);
  return f->write(buf, len);
}

KResult<int64_t> FdTable::recv(int fd, uintptr_t buf, size_t len, int flags) {
  (void)flags;
  auto f = get_ref(fd);
  if (!f) return kerr_t<int64_t>(KError::Badf);
  // recv() with no space still consumes one datagram, unlike read().
  if (auto* inet = f->inet_sock(); inet && inet->sock_type() == DAVEOS_SOCK_DGRAM)
    return inet->recvfrom(buf, len, nullptr);
  return f->read(buf, len);
}

KResult<int64_t> FdTable::sendmsg(int fd, uintptr_t msg_uaddr, int flags) {
  (void)flags;
  KRefPtr<File> f = get_ref(fd);
  if (!f) {
    return kerr_t<int64_t>(KError::Inval);
  }

  GuestMsghdr msg{};
  if (!UAccess::copyin(&msg, msg_uaddr, sizeof(msg))) {
    return kerr_t<int64_t>(KError::Fault);
  }

  if (InetSocketBackend* inet = f->inet_sock();
      inet != nullptr && inet->sock_type() == DAVEOS_SOCK_DGRAM) {
    InetAddr dest{};
    const InetAddr* dest_ptr = nullptr;
    if (msg.msg_name != 0 && msg.msg_namelen > 0) {
      if (auto st = copy_inet_addr(static_cast<uintptr_t>(msg.msg_name),
                                   msg.msg_namelen, dest);
          !st) {
        return kerr_t<int64_t>(st.error());
      }
      dest_ptr = &dest;
    }
    uint8_t stack[2048];
    std::unique_ptr<uint8_t[]> heap;
    uint8_t* buf = stack;
    size_t cap = sizeof(stack);
    size_t total = 0;
    for (uint64_t i = 0; i < msg.msg_iovlen; i++) {
      GuestIovec iov{};
      if (!UAccess::copyin(&iov, static_cast<uintptr_t>(msg.msg_iov) +
                                      i * sizeof(GuestIovec),
                           sizeof(iov))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      if (iov.iov_len == 0) {
        continue;
      }
      size_t const n = static_cast<size_t>(iov.iov_len);
      if (n > DAVEOS_UDP6_DGRAM_MAX - total) {
        return kerr_t<int64_t>(KError::Inval);
      }
      if (total + n > cap) {
        heap.reset(new (std::nothrow) uint8_t[DAVEOS_UDP6_DGRAM_MAX]);
        if (!heap) {
          return kerr_t<int64_t>(KError::Nomem);
        }
        if (total > 0) {
          memcpy(heap.get(), buf, total);
        }
        buf = heap.get();
        cap = DAVEOS_UDP6_DGRAM_MAX;
      }
      if (!UAccess::copyin(buf + total, static_cast<uintptr_t>(iov.iov_base), n)) {
        return kerr_t<int64_t>(KError::Fault);
      }
      total += n;
    }
    return inet->sendto_kbuf(buf, total, dest_ptr);
  }

  if (NlSock* nl = f->nl_sock(); nl != nullptr) {
    NlAddr dest{};
    const NlAddr* dest_ptr = nullptr;
    if (msg.msg_name != 0 && msg.msg_namelen > 0) {
      if (auto st = copy_nl_addr(static_cast<uintptr_t>(msg.msg_name),
                                 msg.msg_namelen, dest);
          !st) {
        return kerr_t<int64_t>(st.error());
      }
      dest_ptr = &dest;
    }
    uint8_t stack[DAVEOS_NL_REQ_MAX];
    size_t total = 0;
    for (uint64_t i = 0; i < msg.msg_iovlen; i++) {
      GuestIovec iov{};
      if (!UAccess::copyin(&iov, static_cast<uintptr_t>(msg.msg_iov) +
                                      i * sizeof(GuestIovec),
                           sizeof(iov))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      if (iov.iov_len == 0) {
        continue;
      }
      if (total + static_cast<size_t>(iov.iov_len) > sizeof(stack)) {
        return kerr_t<int64_t>(KError::Inval);
      }
      if (!UAccess::copyin(stack + total, static_cast<uintptr_t>(iov.iov_base),
                           static_cast<size_t>(iov.iov_len))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      total += static_cast<size_t>(iov.iov_len);
    }
    return nl->send_kbuf({stack, total}, dest_ptr);
  }

  UnixSock* sock = f->unix_sock();
  if (sock == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }

  UnixAddr dest{};
  const UnixAddr* dest_ptr = nullptr;
  if (msg.msg_name != 0 && msg.msg_namelen > 0) {
    if (auto st = copy_unix_addr(static_cast<uintptr_t>(msg.msg_name),
                                 msg.msg_namelen, dest);
        !st) {
      return kerr_t<int64_t>(st.error());
    }
    dest_ptr = &dest;
  }

  if (msg.msg_control != 0 && msg.msg_controllen >= sizeof(GuestCmsghdr)) {
    GuestCmsghdr cmsg{};
    if (!UAccess::copyin(&cmsg, static_cast<uintptr_t>(msg.msg_control),
                         sizeof(cmsg))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    if (cmsg.cmsg_level == DAVEOS_SOL_SOCKET &&
        cmsg.cmsg_type == DAVEOS_SCM_RIGHTS &&
        cmsg.cmsg_len >= sizeof(GuestCmsghdr) + sizeof(int32_t)) {
      size_t nbytes = static_cast<size_t>(cmsg.cmsg_len) - sizeof(GuestCmsghdr);
      size_t nfds = nbytes / sizeof(int32_t);
      if (nfds == 0 || nfds > PIPE_FD_QUEUE) {
        return kerr_t<int64_t>(KError::Inval);
      }
      for (size_t i = 0; i < nfds; i++) {
        int32_t pass_fd = -1;
        if (!UAccess::copyin(
                &pass_fd,
                static_cast<uintptr_t>(msg.msg_control) + sizeof(GuestCmsghdr) +
                    i * sizeof(int32_t),
                sizeof(pass_fd))) {
          return kerr_t<int64_t>(KError::Fault);
        }
        File* payload = get(pass_fd);
        if (payload == nullptr) {
          return kerr_t<int64_t>(KError::Inval);
        }
        if (auto st = sock->send_rights(pass_fd); !st) {
          return kerr_t<int64_t>(st.error());
        }
      }
    }
  }

  if (sock->is_packet()) {
    uint8_t stack[4096];
    std::unique_ptr<uint8_t[]> heap;
    uint8_t* buf = stack;
    size_t cap = sizeof(stack);
    size_t total = 0;
    for (uint64_t i = 0; i < msg.msg_iovlen; i++) {
      GuestIovec iov{};
      if (!UAccess::copyin(&iov, static_cast<uintptr_t>(msg.msg_iov) +
                                      i * sizeof(GuestIovec),
                           sizeof(iov))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      if (iov.iov_len == 0) {
        continue;
      }
      size_t const n = static_cast<size_t>(iov.iov_len);
      if (total + n > DAVEOS_UNIX_DGRAM_MAX) {
        return kerr_t<int64_t>(KError::Inval);
      }
      if (total + n > cap) {
        heap.reset(new (std::nothrow) uint8_t[DAVEOS_UNIX_DGRAM_MAX]);
        if (!heap) {
          return kerr_t<int64_t>(KError::Nomem);
        }
        if (total > 0) {
          memcpy(heap.get(), buf, total);
        }
        buf = heap.get();
        cap = DAVEOS_UNIX_DGRAM_MAX;
      }
      if (!UAccess::copyin(buf + total, static_cast<uintptr_t>(iov.iov_base), n)) {
        return kerr_t<int64_t>(KError::Fault);
      }
      total += n;
    }
    return sock->sendto_kbuf(buf, total, dest_ptr);
  }

  int64_t total = 0;
  for (uint64_t i = 0; i < msg.msg_iovlen; i++) {
    GuestIovec iov{};
    if (!UAccess::copyin(&iov, static_cast<uintptr_t>(msg.msg_iov) +
                                    i * sizeof(GuestIovec),
                         sizeof(iov))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    if (iov.iov_len == 0) {
      continue;
    }
    auto n = sock->write(static_cast<uintptr_t>(iov.iov_base),
                         static_cast<size_t>(iov.iov_len));
    if (!n) {
      return n;
    }
    total += *n;
    if (static_cast<size_t>(*n) < static_cast<size_t>(iov.iov_len)) {
      break;
    }
  }
  return total;
}

KResult<int64_t> FdTable::recvmsg(int fd, uintptr_t msg_uaddr, int flags) {
  (void)flags;
  KRefPtr<File> f = get_ref(fd);
  if (!f) {
    return kerr_t<int64_t>(KError::Inval);
  }
  GuestMsghdr msg{};
  if (!UAccess::copyin(&msg, msg_uaddr, sizeof(msg))) {
    return kerr_t<int64_t>(KError::Fault);
  }

  if (InetSocketBackend* inet = f->inet_sock();
      inet != nullptr && inet->sock_type() == DAVEOS_SOCK_DGRAM) {
    if (msg.msg_iovlen == 0) {
      return kerr_t<int64_t>(KError::Inval);
    }
    GuestIovec iov{};
    if (!UAccess::copyin(&iov, static_cast<uintptr_t>(msg.msg_iov),
                         sizeof(iov))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    InetAddr src{};
    InetAddr* src_ptr =
        (msg.msg_name != 0 && msg.msg_namelen > 0) ? &src : nullptr;
    auto n = inet->recvfrom(static_cast<uintptr_t>(iov.iov_base),
                            static_cast<size_t>(iov.iov_len), src_ptr);
    if (!n) {
      return n;
    }
    if (src_ptr != nullptr) {
      if (auto st = copyout_inet_addr(static_cast<uintptr_t>(msg.msg_name),
                                      msg_uaddr + offsetof(GuestMsghdr,
                                                           msg_namelen),
                                      src);
          !st) {
        return kerr_t<int64_t>(st.error());
      }
    }
    uint64_t const no_control = 0;
    int32_t const no_flags = 0;
    if (!UAccess::copyout(msg_uaddr + offsetof(GuestMsghdr, msg_controllen),
                          &no_control, sizeof(no_control)) ||
        !UAccess::copyout(msg_uaddr + offsetof(GuestMsghdr, msg_flags),
                          &no_flags, sizeof(no_flags))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    return n;
  }

  if (NlSock* nl = f->nl_sock(); nl != nullptr) {
    if (msg.msg_iovlen == 0) {
      return kerr_t<int64_t>(KError::Inval);
    }
    GuestIovec iov{};
    if (!UAccess::copyin(&iov, static_cast<uintptr_t>(msg.msg_iov),
                         sizeof(iov))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    NlAddr src{};
    NlAddr* src_ptr = (msg.msg_name != 0 && msg.msg_namelen > 0) ? &src : nullptr;
    auto n = nl->recv_user(static_cast<uintptr_t>(iov.iov_base),
                           static_cast<size_t>(iov.iov_len), src_ptr);
    if (!n) {
      return n;
    }
    if (src_ptr != nullptr) {
      if (auto st = copyout_nl_addr(static_cast<uintptr_t>(msg.msg_name),
                                    msg_uaddr + offsetof(GuestMsghdr, msg_namelen),
                                    src);
          !st) {
        return kerr_t<int64_t>(st.error());
      }
    }
    uint64_t const no_control = 0;
    int32_t const no_flags = 0;
    if (!UAccess::copyout(msg_uaddr + offsetof(GuestMsghdr, msg_controllen),
                          &no_control, sizeof(no_control)) ||
        !UAccess::copyout(msg_uaddr + offsetof(GuestMsghdr, msg_flags),
                          &no_flags, sizeof(no_flags))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    return n;
  }

  UnixSock* sock = f->unix_sock();
  if (sock == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }

  UnixAddr src{};
  UnixAddr* src_ptr =
      (msg.msg_name != 0 && msg.msg_namelen > 0) ? &src : nullptr;

  /* A pipe wakeup completes the byte copy only. Resume here with the file
   * pinned so the caller also receives its ancillary data and lengths. */
  scheduler.current->io_sender = {};
  int64_t total = 0;
  if (sock->is_packet()) {
    /* First iovec receives the whole datagram (truncate if short). */
    if (msg.msg_iovlen == 0) {
      return kerr_t<int64_t>(KError::Inval);
    }
    GuestIovec iov{};
    if (!UAccess::copyin(&iov, static_cast<uintptr_t>(msg.msg_iov),
                         sizeof(iov))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    auto n = sock->recvfrom(static_cast<uintptr_t>(iov.iov_base),
                            static_cast<size_t>(iov.iov_len), src_ptr);
    if (kis_block(n)) {
      n = thread_wait_io();
    }
    if (!n || *n < 0) {
      return n;
    }
    total = *n;
    if (src_ptr != nullptr) {
      if (auto st = copyout_unix_addr(static_cast<uintptr_t>(msg.msg_name),
                                      msg_uaddr + offsetof(GuestMsghdr,
                                                           msg_namelen),
                                      src);
          !st) {
        return kerr_t<int64_t>(st.error());
      }
    }
  } else {
    for (uint64_t i = 0; i < msg.msg_iovlen; i++) {
      GuestIovec iov{};
      if (!UAccess::copyin(&iov, static_cast<uintptr_t>(msg.msg_iov) +
                                      i * sizeof(GuestIovec),
                           sizeof(iov))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      if (iov.iov_len == 0) {
        continue;
      }
      auto n = sock->read(static_cast<uintptr_t>(iov.iov_base),
                          static_cast<size_t>(iov.iov_len));
      if (kis_block(n)) {
        n = thread_wait_io();
      }
      if (!n || *n < 0) {
        return n;
      }
      total += *n;
      if (*n == 0 || f->sock_opts().passcred ||
          static_cast<size_t>(*n) < static_cast<size_t>(iov.iov_len)) {
        break;
      }
    }
  }

  uint64_t out_controllen = 0;
  constexpr int32_t kMsgCtrunc = 8;
  int32_t out_flags = 0;
  int32_t fds[PIPE_FD_QUEUE];
  size_t nfds = 0;
  /* These descriptors aren't the caller's until all copyouts succeed. */
  auto fail_receive = [&](KError err) {
    while (nfds != 0) {
      fds_[static_cast<size_t>(fds[--nfds])].reset();
    }
    return kerr_t<int64_t>(err);
  };
  if (msg.msg_control != 0) {
    const size_t capacity = msg.msg_controllen > sizeof(GuestCmsghdr)
        ? (msg.msg_controllen - sizeof(GuestCmsghdr)) / sizeof(int32_t) : 0;
    for (;;) {
      auto got = sock->recv_file();
      if (!got) {
        if (got.error() != KError::NotFound && got.error() != KError::Again &&
            got.error() != KError::Inval && got.error() != KError::Notsup) {
          return fail_receive(got.error());
        }
        break;
      }
      if (nfds >= capacity || nfds >= PIPE_FD_QUEUE) {
        (*got)->put();
        out_flags |= kMsgCtrunc;
        continue;
      }
      auto installed = adopt_file(*got);
      if (!installed) {
        out_flags |= kMsgCtrunc;
        continue;
      }
      fds[nfds++] = *installed;
    }
    if (nfds > 0) {
      const size_t bytes = nfds * sizeof(int32_t);
      GuestCmsghdr cmsg{};
      cmsg.cmsg_len = sizeof(GuestCmsghdr) + bytes;
      cmsg.cmsg_level = DAVEOS_SOL_SOCKET;
      cmsg.cmsg_type = DAVEOS_SCM_RIGHTS;
      if (!UAccess::copyout(static_cast<uintptr_t>(msg.msg_control), &cmsg,
                            sizeof(cmsg)) ||
          !UAccess::copyout(static_cast<uintptr_t>(msg.msg_control) +
                                sizeof(GuestCmsghdr),
                            fds, bytes)) {
        return fail_receive(KError::Fault);
      }
      out_controllen = (cmsg.cmsg_len + 7u) & ~7ull;
      if (out_controllen > msg.msg_controllen) {
        out_controllen = msg.msg_controllen;
      }
    }
  }
  const auto& sender = scheduler.current->io_sender;
  if (f->sock_opts().passcred && msg.msg_control != 0 && sender.pid != 0) {
    DaveosUcred cred = visible_cred(sender);
    size_t need = sizeof(GuestCmsghdr) + sizeof(cred);
    size_t aligned = (need + 7u) & ~size_t{7};
    if (out_controllen + need <= msg.msg_controllen) {
      uintptr_t dst =
          static_cast<uintptr_t>(msg.msg_control) + out_controllen;
      GuestCmsghdr cmsg{};
      cmsg.cmsg_len = need;
      cmsg.cmsg_level = DAVEOS_SOL_SOCKET;
      cmsg.cmsg_type = DAVEOS_SCM_CREDENTIALS;
      if (!UAccess::copyout(dst, &cmsg, sizeof(cmsg)) ||
          !UAccess::copyout(dst + sizeof(GuestCmsghdr), &cred, sizeof(cred))) {
        return fail_receive(KError::Fault);
      }
      out_controllen += aligned;
      if (out_controllen > msg.msg_controllen) {
        out_controllen = msg.msg_controllen;
      }
    } else {
      out_flags |= kMsgCtrunc;
    }
  }
  // POSIX recvmsg writes the control length actually delivered. Leaving the
  // caller's buffer size in place makes libraries walk uninitialized cmsghdrs.
  if (!UAccess::copyout(msg_uaddr + offsetof(GuestMsghdr, msg_controllen),
                        &out_controllen, sizeof(out_controllen)) ||
      !UAccess::copyout(msg_uaddr + offsetof(GuestMsghdr, msg_flags), &out_flags,
                        sizeof(out_flags))) {
    return fail_receive(KError::Fault);
  }
  return total;
}

KStatus FdTable::shutdown(int fd, int how) {
  auto f = get_ref(fd);
  if (!f) {
    return kerr(KError::Inval);
  }
  if (InetSocketBackend* inet = f->inet_sock(); inet != nullptr) {
    return inet->shutdown(how);
  }
  UnixSock* sock = f->unix_sock();
  if (sock == nullptr) {
    return kerr(KError::Inval);
  }
  return sock->shutdown(how);
}

KStatus FdTable::getsockname(int fd, uintptr_t addr_uaddr,
                             uintptr_t addrlen_uaddr) {
  auto f = get_ref(fd);
  if (!f) {
    return kerr(KError::Inval);
  }
  if (NlSock* nl = f->nl_sock(); nl != nullptr) {
    NlAddr local{};
    if (auto st = nl->local(local); !st) {
      return st;
    }
    return copyout_nl_addr(addr_uaddr, addrlen_uaddr, local);
  }
  if (PacketSock* ps = f->packet_sock(); ps != nullptr) {
    return copyout_ll_addr(addr_uaddr, addrlen_uaddr, ps->local_addr());
  }
  if (InetSocketBackend* inet = f->inet_sock(); inet != nullptr) {
    InetAddr local{};
    if (auto st = inet->get_local_addr(local); !st) {
      return st;
    }
    return copyout_inet_addr(addr_uaddr, addrlen_uaddr, local);
  }
  UnixSock* sock = f->unix_sock();
  if (sock == nullptr) {
    return kerr(KError::Inval);
  }
  return copyout_unix_addr(addr_uaddr, addrlen_uaddr, sock->local_addr());
}

KStatus FdTable::getpeername(int fd, uintptr_t addr_uaddr,
                             uintptr_t addrlen_uaddr) {
  auto f = get_ref(fd);
  if (!f) {
    return kerr(KError::Inval);
  }
  if (NlSock* nl = f->nl_sock(); nl != nullptr) {
    NlAddr peer{};
    if (auto st = nl->peer(peer); !st) {
      return st;
    }
    return copyout_nl_addr(addr_uaddr, addrlen_uaddr, peer);
  }
  if (InetSocketBackend* inet = f->inet_sock(); inet != nullptr) {
    InetAddr peer{};
    if (auto st = inet->get_peer_addr(peer); !st) {
      return st;
    }
    return copyout_inet_addr(addr_uaddr, addrlen_uaddr, peer);
  }
  UnixSock* sock = f->unix_sock();
  if (sock == nullptr) {
    return kerr(KError::Inval);
  }
  if (!sock->has_peer_addr()) {
    return kerr(KError::Inval);
  }
  return copyout_unix_addr(addr_uaddr, addrlen_uaddr, sock->peer_addr());
}

KStatus FdTable::getsockopt(int fd, int level, int optname,
                            uintptr_t optval_uaddr, uintptr_t optlen_uaddr) {
  auto f = get_ref(fd);
  if (!f) {
    return kerr(KError::Inval);
  }
  UnixSock* us = f->unix_sock();
  InetSocketBackend* inet = f->inet_sock();
  NlSock* nl = f->nl_sock();
  PacketSock* pkt = f->packet_sock();
  if (us == nullptr && inet == nullptr && nl == nullptr && pkt == nullptr) {
    return kerr(KError::Inval);
  }
  const bool is_stream_inet =
      inet != nullptr && inet->sock_type() == DAVEOS_SOCK_STREAM;

  uint32_t len = 0;
  if (!UAccess::copyin(&len, optlen_uaddr, sizeof(len))) {
    return kerr(KError::Fault);
  }

  auto write_int = [&](int v) -> KStatus {
    if (len < sizeof(int)) {
      return kerr(KError::Inval);
    }
    if (!UAccess::copyout(optval_uaddr, &v, sizeof(v))) {
      return kerr(KError::Fault);
    }
    uint32_t out_len = sizeof(int);
    if (!UAccess::copyout(optlen_uaddr, &out_len, sizeof(out_len))) {
      return kerr(KError::Fault);
    }
    return kok();
  };

  auto& opts = f->sock_opts();

  if (level == DAVEOS_SOL_SOCKET) {
    switch (optname) {
      case DAVEOS_SO_PEERCRED: {
        if (us == nullptr || len < sizeof(DaveosUcred)) {
          return kerr(KError::Inval);
        }
        const DaveosUcred cred = visible_cred(us->peer_cred());
        if (!UAccess::copyout(optval_uaddr, &cred, sizeof(cred))) {
          return kerr(KError::Fault);
        }
        uint32_t out_len = sizeof(DaveosUcred);
        if (!UAccess::copyout(optlen_uaddr, &out_len, sizeof(out_len))) {
          return kerr(KError::Fault);
        }
        return kok();
      }
      case DAVEOS_SO_TYPE: {
        int type = 0;
        if (us != nullptr) {
          if (us->kind() == UnixSock::Kind::Stream) {
            type = DAVEOS_SOCK_STREAM;
          } else if (us->kind() == UnixSock::Kind::Dgram) {
            type = DAVEOS_SOCK_DGRAM;
          } else {
            type = DAVEOS_SOCK_SEQPACKET;
          }
        } else if (inet != nullptr) {
          type = inet->sock_type();
        } else if (pkt != nullptr) {
          type = DAVEOS_SOCK_RAW;
        } else {
          type = DAVEOS_SOCK_DGRAM;
        }
        return write_int(type);
      }
      case DAVEOS_SO_ERROR: {
        int err = opts.last_error;
        opts.last_error = 0;
        if (inet != nullptr) {
          int const inet_err = inet->take_so_error();
          if (inet_err != 0) {
            err = inet_err;
          }
        }
        return write_int(err);
      }
      case DAVEOS_SO_REUSEADDR:
        return write_int(opts.reuseaddr ? 1 : 0);
      case DAVEOS_SO_REUSEPORT:
        return write_int(opts.reuseport ? 1 : 0);
      case DAVEOS_SO_PASSCRED:
        return write_int(opts.passcred ? 1 : 0);
      case DAVEOS_SO_BROADCAST:
        return write_int(opts.broadcast ? 1 : 0);
      case DAVEOS_SO_BINDTODEVICE: {
        char name[16]{};
        if (!inet) return kerr(KError::Inval);
        if (auto st = inet->get_bound_if(name); !st) return st;
        uint32_t n = 0;
        while (name[n] != '\0') {
          n++;
        }
        n++;
        if (len < n) {
          return kerr(KError::Inval);
        }
        if (!UAccess::copyout(optval_uaddr, name, n)) {
          return kerr(KError::Fault);
        }
        if (!UAccess::copyout(optlen_uaddr, &n, sizeof(n))) {
          return kerr(KError::Fault);
        }
        return kok();
      }
      case DAVEOS_SO_KEEPALIVE:
        return write_int(is_stream_inet ? inet->keepalive_enabled()
                                        : opts.non_tcp_keepalive);
      case DAVEOS_SO_SNDBUF:
        return write_int(static_cast<int>(opts.sndbuf));
      case DAVEOS_SO_RCVBUF:
        if (is_stream_inet) {
          return write_int(static_cast<int>(inet->rx_cap()));
        }
        return write_int(static_cast<int>(opts.rcvbuf));
      case DAVEOS_SO_RCVTIMEO:
      case DAVEOS_SO_SNDTIMEO: {
        if (len < 16) {
          return kerr(KError::Inval);
        }
        const int64_t us = optname == DAVEOS_SO_RCVTIMEO ? opts.rcvtimeo_us
                                                         : opts.sndtimeo_us;
        int64_t tv[2] = {us / 1000000, us % 1000000};
        if (!UAccess::copyout(optval_uaddr, tv, sizeof(tv))) {
          return kerr(KError::Fault);
        }
        uint32_t out_len = 16;
        if (!UAccess::copyout(optlen_uaddr, &out_len, sizeof(out_len))) {
          return kerr(KError::Fault);
        }
        return kok();
      }
      default:
        break;
    }
  }

  if ((level == DAVEOS_IPPROTO_TCP || level == DAVEOS_SOL_SOCKET) &&
      optname == DAVEOS_TCP_NODELAY && is_stream_inet) {
    return write_int(opts.tcp_nodelay ? 1 : 0);
  }
  if (level == DAVEOS_IPPROTO_TCP && is_stream_inet) {
    switch (optname) {
      case DAVEOS_TCP_KEEPIDLE:
        return write_int(inet->keepalive_idle());
      case DAVEOS_TCP_KEEPINTVL:
        return write_int(inet->keepalive_intvl());
      case DAVEOS_TCP_KEEPCNT:
        return write_int(inet->keepalive_cnt());
    }
  }

  return kerr(KError::Inval);
}

KStatus FdTable::setsockopt(int fd, int level, int optname,
                            uintptr_t optval_uaddr, uint32_t optlen) {
  auto f = get_ref(fd);
  if (!f) {
    return kerr(KError::Inval);
  }
  UnixSock* us = f->unix_sock();
  InetSocketBackend* inet = f->inet_sock();
  NlSock* nl = f->nl_sock();
  PacketSock* pkt = f->packet_sock();
  if (us == nullptr && inet == nullptr && nl == nullptr && pkt == nullptr) {
    return kerr(KError::Inval);
  }
  const bool is_stream_inet =
      inet != nullptr && inet->sock_type() == DAVEOS_SOCK_STREAM;

  auto read_int = [&](int& out) -> KStatus {
    if (optlen < sizeof(int)) {
      return kerr(KError::Inval);
    }
    if (!UAccess::copyin(&out, optval_uaddr, sizeof(int))) {
      return kerr(KError::Fault);
    }
    return kok();
  };

  auto clamp_buf = [](int v) -> uint32_t {
    constexpr uint32_t kMinBuf = 4096;
    constexpr uint32_t kMaxBuf = 4u * 1024u * 1024u;
    if (v <= 0) {
      return kMinBuf;
    }
    uint32_t u = static_cast<uint32_t>(v);
    if (u < kMinBuf) return kMinBuf;
    if (u > kMaxBuf) return kMaxBuf;
    return u;
  };

  auto& opts = f->sock_opts();

  if (level == DAVEOS_SOL_SOCKET) {
    int v = 0;
    switch (optname) {
      case DAVEOS_SO_REUSEADDR:
        if (auto st = read_int(v); !st) return st;
        opts.reuseaddr = v != 0;
        return kok();
      case DAVEOS_SO_REUSEPORT:
        if (auto st = read_int(v); !st) return st;
        opts.reuseport = v != 0;
        return kok();
      case DAVEOS_SO_PASSCRED:
        if (auto st = read_int(v); !st) return st;
        opts.passcred = v != 0;
        return kok();
      case DAVEOS_SO_BROADCAST:
        if (auto st = read_int(v); !st) return st;
        opts.broadcast = v != 0;
        return kok();
      case DAVEOS_SO_BINDTODEVICE: {
        if (inet == nullptr) {
          return kerr(KError::Inval);
        }
        if (optlen == 0) {
          return inet->set_bound_if_checked(nullptr);
        }
        char name[16]{};
        uint32_t n = optlen < sizeof(name) ? optlen : sizeof(name) - 1;
        if (!UAccess::copyin(name, optval_uaddr, n)) {
          return kerr(KError::Fault);
        }
        name[sizeof(name) - 1] = '\0';
        return inet->set_bound_if_checked(name[0] == '\0' ? nullptr : name);
      }
      case DAVEOS_SO_KEEPALIVE:
        if (auto st = read_int(v); !st) return st;
        if (is_stream_inet) {
          inet->set_keepalive(v != 0);
        } else {
          opts.non_tcp_keepalive = v != 0;
        }
        return kok();
      case DAVEOS_SO_SNDBUF:
        if (auto st = read_int(v); !st) return st;
        opts.sndbuf = clamp_buf(v);
        return kok();
      case DAVEOS_SO_RCVBUF:
        if (auto st = read_int(v); !st) return st;
        opts.rcvbuf = clamp_buf(v);
        if (is_stream_inet) {
          return inet->set_rcvbuf(opts.rcvbuf);
        }
        return kok();
      case DAVEOS_SO_RCVTIMEO:
      case DAVEOS_SO_SNDTIMEO: {
        if (optlen < 16) {
          return kerr(KError::Inval);
        }
        int64_t tv[2]{};
        if (!UAccess::copyin(tv, optval_uaddr, sizeof(tv))) {
          return kerr(KError::Fault);
        }
        if (tv[0] < 0 || tv[1] < 0 || tv[1] >= 1000000) {
          return kerr(KError::Inval);
        }
        int64_t us = tv[0] * 1000000 + tv[1];
        if (tv[0] > (INT64_MAX / 1000000)) {
          us = INT64_MAX;
        }
        if (optname == DAVEOS_SO_RCVTIMEO) {
          opts.rcvtimeo_us = us;
        } else {
          opts.sndtimeo_us = us;
        }
        return kok();
      }
      case DAVEOS_SO_NOSIGPIPE:
        if (auto st = read_int(v); !st) return st;
        return kok();
      case DAVEOS_SO_TYPE:
      case DAVEOS_SO_ERROR:
      case DAVEOS_SO_PEERCRED:
        return kerr(KError::Inval);
      default:
        break;
    }
  }

  if ((level == DAVEOS_IPPROTO_TCP || level == DAVEOS_SOL_SOCKET) &&
      optname == DAVEOS_TCP_NODELAY && is_stream_inet) {
    int v = 0;
    if (auto st = read_int(v); !st) return st;
    opts.tcp_nodelay = v != 0;
    return kok();
  }
  if (level == DAVEOS_IPPROTO_TCP && is_stream_inet &&
      (optname == DAVEOS_TCP_KEEPIDLE || optname == DAVEOS_TCP_KEEPINTVL ||
       optname == DAVEOS_TCP_KEEPCNT)) {
    int v = 0;
    if (auto st = read_int(v); !st) return st;
    return inet->set_keepalive_option(optname, v);
  }

  return kerr(KError::Inval);
}
