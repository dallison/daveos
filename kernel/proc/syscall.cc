#include "svc.h"

#include "cpu.h"
#include "oom.h"
#include "cyw43455.h"
#include "dev/service_wifi.h"
#include "fault.h"
#include "daveos_syscalls.h"
#include "filelock.h"

#include <cstring>
#include <new>
#include <span>
#include "fault.h"
#include "ipv4.h"
#include "ipv6.h"
#include "netlink.h"
#include "irqsave.h"
#include "kmod.h"
#include "klock.h"
#include "klog.h"
#include "kprof.h"
#include "tcp.h"
#include "udp.h"
#include "unixsock.h"
#include "kresult.h"
#include "landlock.h"
#include "memfd.h"
#include "pmm.h"
#include "ns.h"
#include "process.h"
#include "pidfd.h"
#include "ptrace.h"
#include "random.h"
#include "seccomp.h"
#include "signal.h"
#include "sysvipc.h"
#include "subspace/server.h"
#include "subspace/server_wire.h"
#if DAVEOS_CONFIG_SERVICES
#include "subspace/service_endpoint.h"
#endif
#include "syscall_abi.h"
#include "timer.h"
#include "trapframe.h"
#include "tzdb.h"
#include "uaccess.h"
#include "safety.h"
#include "uthread.h"
#include "uart.h"
#include "uts.h"
#include "version.h"
#include "aio.h"
#include "vfs.h"
#include "vmm.h"

#include <davecc_guest_syscalls.h> /* DAVE_UTSNAME_LENGTH */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string_view>
#include <time.h>
#include <vector>

namespace {

static_assert(-k_intr_errno == DAVEOS_EINTR);

/* Same IFF_* set netlink and DAVEOS_NETIF_LIST report. */
uint32_t netif_iff_flags(char const* name, bool v4_on, bool v6_on) {
  bool const lo = name != nullptr && std::strcmp(name, "lo") == 0;
  uint32_t flags = lo ? DAVEOS_IFF_LOOPBACK
                      : (DAVEOS_IFF_BROADCAST | DAVEOS_IFF_MULTICAST);
  if (lo || v4_on || v6_on) {
    flags |= DAVEOS_IFF_UP | DAVEOS_IFF_RUNNING;
  }
  return flags;
}

/* Syscalls that leave the process unchanged, or can simply be repeated, when
 * they run out of memory. */
bool oom_retryable(uint64_t nr) {
  switch (nr) {
    case __NR_clone:
    case __NR_clone3:
    case __NR_execve:
    case __NR_execveat:
    case __NR_mmap:
    case __NR_mprotect:
    case __NR_brk:
      return true;
    default:
      return false;
  }
}

bool restartable_syscall(uint64_t nr, int64_t a1) {
  switch (nr) {
    case __NR_read:
    case __NR_write:
    case __NR_pread64:
    case __NR_pwrite64:
    case __NR_preadv:
    case __NR_pwritev:
    case __NR_readv:
    case __NR_writev:
    case __NR_flock:
    case __NR_accept:
    case __NR_accept4:
    case __NR_sendto:
    case __NR_recvfrom:
    case __NR_sendmsg:
    case __NR_recvmsg:
    case __NR_wait4:
    case __NR_waitid:
    case DAVEOS_SYS_SENDFD:
    case DAVEOS_SYS_RECVFD:
    case DAVEOS_SYS_THREAD_JOIN:
    case DAVEOS_SYS_PIPE_MSG:
      return true;
    case DAVEOS_SYS_THREAD_SLEEP:
      return a1 == 0;
    case __NR_fcntl:
      return a1 == 7 || a1 == 38; /* F_SETLKW / F_OFD_SETLKW */
    case __NR_openat:
      return true; /* a FIFO open waits for the other end */
    default:
      return false;
  }
}

KResult<int64_t> sys_write(TrapFrame* tf, int64_t fd, uintptr_t buf,
                        uint64_t len) {
  if (len == 0) {
    return int64_t{0};
  }

  if (!trap_from_el0(tf)) {
    if (buf == 0) {
      return kerr_t<int64_t>(KError::Inval);
    }
    uart.write(reinterpret_cast<const char*>(buf), static_cast<size_t>(len));
    return static_cast<int64_t>(len);
  }

  if (Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return Process::current->fds.write(static_cast<int>(fd), buf,
                                     static_cast<size_t>(len));
}

KResult<int64_t> sys_read(TrapFrame* tf, int64_t fd, uintptr_t buf,
                       uint64_t len) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return Process::current->fds.read(static_cast<int>(fd), buf,
                                    static_cast<size_t>(len));
}

struct SysIovec {
  uint64_t iov_base;
  uint64_t iov_len;
};

constexpr int kUioMaxIov = 1024;

KResult<int64_t> sys_readv(TrapFrame* tf, int64_t fd, uintptr_t iov_uaddr,
                           int iovcnt) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (iovcnt < 0 || iovcnt > kUioMaxIov) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (iovcnt == 0) {
    return int64_t{0};
  }
  int64_t total = 0;
  for (int i = 0; i < iovcnt; i++) {
    SysIovec iov{};
    if (!UAccess::copyin(
            &iov, iov_uaddr + static_cast<uintptr_t>(i) * sizeof(SysIovec),
            sizeof(iov))) {
      return total > 0 ? total : kerr_t<int64_t>(KError::Fault);
    }
    if (iov.iov_len == 0) {
      continue;
    }
    auto r = Process::current->fds.read(static_cast<int>(fd),
                                        static_cast<uintptr_t>(iov.iov_base),
                                        static_cast<size_t>(iov.iov_len));
    if (!r) {
      return total > 0 ? total : r;
    }
    total += *r;
    if (static_cast<uint64_t>(*r) < iov.iov_len) {
      break;
    }
  }
  return total;
}

KResult<int64_t> sys_writev(TrapFrame* tf, int64_t fd, uintptr_t iov_uaddr,
                            int iovcnt) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (iovcnt < 0 || iovcnt > kUioMaxIov) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (iovcnt == 0) {
    return int64_t{0};
  }
  int64_t total = 0;
  for (int i = 0; i < iovcnt; i++) {
    SysIovec iov{};
    if (!UAccess::copyin(
            &iov, iov_uaddr + static_cast<uintptr_t>(i) * sizeof(SysIovec),
            sizeof(iov))) {
      return total > 0 ? total : kerr_t<int64_t>(KError::Fault);
    }
    if (iov.iov_len == 0) {
      continue;
    }
    auto r = Process::current->fds.write(static_cast<int>(fd),
                                         static_cast<uintptr_t>(iov.iov_base),
                                         static_cast<size_t>(iov.iov_len));
    if (!r) {
      return total > 0 ? total : r;
    }
    total += *r;
    if (static_cast<uint64_t>(*r) < iov.iov_len) {
      break;
    }
  }
  return total;
}

KResult<int64_t> sys_preadv(TrapFrame* tf, int64_t fd, uintptr_t iov_uaddr,
                            int iovcnt, int64_t off, bool writing) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (off < 0 || iovcnt < 0 || iovcnt > kUioMaxIov) {
    return kerr_t<int64_t>(KError::Inval);
  }
  KRefPtr<File> f = Process::current->fds.file_ref(static_cast<int>(fd));
  if (!f) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (!f->seekable()) {
    return kerr_t<int64_t>(KError::Inval);
  }
  int64_t total = 0;
  int64_t pos = off;
  for (int i = 0; i < iovcnt; i++) {
    SysIovec iov{};
    if (!UAccess::copyin(
            &iov, iov_uaddr + static_cast<uintptr_t>(i) * sizeof(SysIovec),
            sizeof(iov))) {
      return total > 0 ? total : kerr_t<int64_t>(KError::Fault);
    }
    if (iov.iov_len == 0) {
      continue;
    }
    auto r = writing ? f->pwrite(static_cast<uintptr_t>(iov.iov_base),
                                 static_cast<size_t>(iov.iov_len),
                                 static_cast<size_t>(pos))
                     : f->pread(static_cast<uintptr_t>(iov.iov_base),
                                static_cast<size_t>(iov.iov_len),
                                static_cast<size_t>(pos));
    if (!r) {
      return total > 0 ? total : r;
    }
    total += *r;
    pos += *r;
    if (static_cast<uint64_t>(*r) < iov.iov_len) {
      break;
    }
  }
  return total;
}

KResult<int64_t> sys_lseek(TrapFrame* tf, int64_t fd, int64_t offset,
                           int whence) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return Process::current->fds.lseek(static_cast<int>(fd), offset, whence);
}

/* pread64/pwrite64. The offset is not the file position, so two threads can
 * transfer at different places in one descriptor without racing on lseek. */
int64_t sys_positioned(TrapFrame* tf, int64_t fd, uintptr_t buf, uint64_t len,
                       int64_t off, bool writing) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  if (off < 0) {
    return -DAVEOS_EINVAL;
  }
  KRefPtr<File> f = Process::current->fds.file_ref(static_cast<int>(fd));
  if (!f) {
    return kresult_to_errno(kerr_t<int64_t>(KError::Inval));
  }
  if (!f->seekable()) {
    return -DAVEOS_ESPIPE;
  }
  auto r = writing ? f->pwrite(buf, static_cast<size_t>(len),
                               static_cast<size_t>(off))
                   : f->pread(buf, static_cast<size_t>(len),
                              static_cast<size_t>(off));
  return io_errno(r, static_cast<int>(fd));
}

KStatus sys_realpath(TrapFrame* tf, uintptr_t path_uaddr, uintptr_t buf_uaddr,
                     uint64_t buflen) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr(KError::Fault);
  }
  return Process::current->fds.realpath(path, buf_uaddr,
                                        static_cast<size_t>(buflen));
}

int64_t dl_errno(const KResult<int64_t>& r) {
  if (r) {
    return *r;
  }
  switch (r.error()) {
    case KError::NotFound:
      return -DAVEOS_ENOENT;
    case KError::Inval:
      return -DAVEOS_EINVAL;
    case KError::Nomem:
      return -DAVEOS_ENOMEM;
    case KError::Fault:
      return -DAVEOS_EFAULT;
    default:
      return -DAVEOS_EIO;
  }
}

int64_t open_errno(const KResult<int>& r) {
  if (r) {
    return *r;
  }
  if (r.error() == KError::IoBlock) {
    return thread_wait_io();
  }
  if (r.error() == KError::Intr) {
    return -DAVEOS_EINTR;
  }
  return kerror_to_errno(r.error());
}

int64_t mk_errno(const KStatus& s) {
  if (s) {
    return 0;
  }
  switch (s.error()) {
    case KError::Exist:
      return -DAVEOS_EEXIST;
    case KError::NotFound:
      return -DAVEOS_ENOENT;
    case KError::Fault:
      return -DAVEOS_EFAULT;
    case KError::Nomem:
      return -DAVEOS_ENOMEM;
    case KError::Inval:
      return -DAVEOS_EINVAL;
    default:
      return kerror_to_errno(s.error());
  }
}

KResult<int> sys_open(TrapFrame* tf, uintptr_t path_uaddr, int flags,
                      int mode) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr_t<int>(KError::Fault);
  }
  return Process::current->fds.open(path, flags, static_cast<uint32_t>(mode));
}

/* O_NONBLOCK on |fd|: a would-block result becomes EAGAIN instead of a sleep. */
bool fd_is_nonblock(int fd) {
  if (Process::current == nullptr) {
    return false;
  }
  File* f = Process::current->fds.file(fd);
  return f != nullptr && (f->status_flags() & VFS_O_NONBLOCK) != 0;
}

/*
 * Marks the current thread as doing non-blocking I/O for the enclosing scope
 * when |fd| is O_NONBLOCK (see io_nonblock_now in thread.h).
 */
constexpr int kMsgDontwait = 0x40;

class NonblockIoScope {
 public:
  explicit NonblockIoScope(int fd, bool force_nonblock = false) {
    if ((force_nonblock || fd_is_nonblock(fd)) &&
        scheduler.current != nullptr) {
      thread_ = scheduler.current;
      thread_->io_nonblock = 1;
    }
  }
  ~NonblockIoScope() {
    if (thread_ != nullptr) {
      thread_->io_nonblock = 0;
    }
  }
  NonblockIoScope(const NonblockIoScope&) = delete;
  NonblockIoScope& operator=(const NonblockIoScope&) = delete;

 private:
  Thread* thread_ = nullptr;
};

class SockTimeoutScope {
 public:
  SockTimeoutScope(int fd, bool recv) {
    if (scheduler.current == nullptr || Process::current == nullptr) {
      return;
    }
    File* f = Process::current->fds.file(fd);
    if (f == nullptr) {
      return;
    }
    const int64_t us =
        recv ? f->sock_opts().rcvtimeo_us : f->sock_opts().sndtimeo_us;
    if (us <= 0) {
      return;
    }
    thread_ = scheduler.current;
    thread_->sock_timeout_us = us;
  }
  ~SockTimeoutScope() {
    if (thread_ != nullptr) {
      thread_->sock_timeout_us = 0;
    }
  }
  SockTimeoutScope(const SockTimeoutScope&) = delete;
  SockTimeoutScope& operator=(const SockTimeoutScope&) = delete;

 private:
  Thread* thread_ = nullptr;
};

/* Syscall result for an I/O call on |fd| that returned |r| (not IoBlock). */
template <class T>
int64_t io_errno(const KResult<T>& r, int fd, bool force_nonblock = false) {
  if (!r.has_value() && r.error() == KError::Again &&
      (force_nonblock || fd_is_nonblock(fd))) {
    return -DAVEOS_EAGAIN;
  }
  return kresult_to_errno(r);
}

/* TCP write parks with IoBlock; ACK wakeup returns k_io_block_errno so the
 * original write is retried in thread context. */
template <class Fn>
int64_t finish_write_io(Fn&& op, int fd, bool force_nonblock = false) {
  for (;;) {
    auto r = op();
    int64_t result =
        kis_block(r) ? thread_wait_io() : io_errno(r, fd, force_nonblock);
    if (result != k_io_block_errno) {
      return result;
    }
  }
}

/*
 * openat: a relative |path| resolves from |dirfd|, which must be an open
 * directory, or from the cwd for AT_FDCWD. Absolute paths ignore |dirfd|.
 */
KResult<int> sys_openat(TrapFrame* tf, int dirfd, uintptr_t path_uaddr,
                        int flags, int mode) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr_t<int>(KError::Fault);
  }
  /* Linux ignores dirfd when the pathname is absolute. */
  if (dirfd == DAVEOS_AT_FDCWD || path[0] == '/') {
    return Process::current->fds.open(path, flags,
                                      static_cast<uint32_t>(mode));
  }
  File* base = Process::current->fds.file(dirfd);
  if (base == nullptr) {
    return kerr_t<int>(KError::Inval); /* EBADF */
  }
  Vnode* dir = base->path_node();
  if (dir == nullptr || dir->kind() != VnodeKind::Dir) {
    return kerr_t<int>(KError::Inval); /* ENOTDIR */
  }
  return Process::current->fds.open_at(dir, path, flags,
                                       static_cast<uint32_t>(mode));
}

KStatus sys_close(TrapFrame* tf, int64_t fd) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.close(static_cast<int>(fd));
}

KStatus sys_ftruncate(TrapFrame* tf, int64_t fd, int64_t length) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.ftruncate(static_cast<int>(fd), length);
}

KStatus sys_truncate(TrapFrame* tf, uintptr_t path_uaddr, int64_t length) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr(KError::Fault);
  }
  return Process::current->fds.truncate_path(path, length);
}

KStatus sys_fsync(TrapFrame* tf, int64_t fd) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.fsync(static_cast<int>(fd));
}

KStatus sys_fallocate(TrapFrame* tf, int64_t fd, int mode, int64_t offset,
                      int64_t len) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.fallocate(static_cast<int>(fd), mode, offset,
                                         len);
}

KStatus sys_fadvise(TrapFrame* tf, int64_t fd, int64_t offset, int64_t len,
                    int advice) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.fadvise(static_cast<int>(fd), offset, len,
                                       advice);
}

/* Build /dev/shm/<name> from a POSIX shm name ("/foo" or "foo"). */
KStatus shm_path_from_name(const char* name, char* out, size_t out_len) {
  if (name == nullptr || out == nullptr || out_len < 10) {
    return kerr(KError::Inval);
  }
  const char* base = name;
  if (base[0] == '/') {
    base++;
  }
  if (base[0] == '\0') {
    return kerr(KError::Inval);
  }
  for (const char* p = base; *p != '\0'; p++) {
    if (*p == '/') {
      return kerr(KError::Inval); /* only one path component */
    }
  }
  const char prefix[] = "/dev/shm/";
  size_t plen = sizeof(prefix) - 1;
  size_t nlen = strlen(base);
  if (plen + nlen + 1 > out_len) {
    return kerr(KError::Inval);
  }
  memcpy(out, prefix, plen);
  memcpy(out + plen, base, nlen);
  out[plen + nlen] = '\0';
  return kok();
}

KResult<int> sys_shm_open(TrapFrame* tf, uintptr_t name_uaddr, int flags,
                          int mode) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  char name[VFS_NAME_MAX];
  if (!UAccess::copyinstr(name, name_uaddr, sizeof(name))) {
    return kerr_t<int>(KError::Fault);
  }
  char path[VFS_NAME_MAX];
  if (auto st = shm_path_from_name(name, path, sizeof(path)); !st) {
    return kerr_t<int>(st.error());
  }
  return Process::current->fds.open(path, flags, static_cast<uint32_t>(mode));
}

KStatus sys_shm_unlink(TrapFrame* tf, uintptr_t name_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  char name[VFS_NAME_MAX];
  if (!UAccess::copyinstr(name, name_uaddr, sizeof(name))) {
    return kerr(KError::Fault);
  }
  char path[VFS_NAME_MAX];
  if (auto st = shm_path_from_name(name, path, sizeof(path)); !st) {
    return st;
  }
  return Process::current->fds.unlink(path, Process::current->fds.cwd());
}

/*
 * Base directory for |path| under |dirfd| (the *at family). AT_FDCWD is the
 * cwd; otherwise |dirfd| must be an open directory. An absolute |path|
 * ignores |dirfd|, as on Linux.
 */
/* clone(2)/clone3(2) error as -errno (DaveOS values). */
static int64_t clone_error(KError e) {
  switch (e) {
    case KError::Perm:
      return -DAVEOS_EPERM;
    case KError::Inval:
      return -DAVEOS_EINVAL;
    case KError::Nomem:
      return -DAVEOS_ENOMEM;
    case KError::Again:
      return -DAVEOS_EAGAIN;
    case KError::Fault:
      return -DAVEOS_EFAULT;
    default:
      return -DAVEOS_EIO;
  }
}

/* futex(2) error as -errno (DaveOS values) for a failed wait or wake. */
static int64_t futex_error(KError e) {
  switch (e) {
    case KError::Again:
      return -DAVEOS_EAGAIN;
    case KError::Fault:
      return -DAVEOS_EFAULT;
    case KError::Intr:
      return -DAVEOS_EINTR;
    default:
      return -DAVEOS_EINVAL;
  }
}

KResult<Vnode*> path_base(int dirfd, const char* path) {
  if (Process::current == nullptr) {
    return kerr_t<Vnode*>(KError::Inval);
  }
  if (path[0] == '/' || dirfd == DAVEOS_AT_FDCWD) {
    return Process::current->fds.cwd();
  }
  File* f = Process::current->fds.file(dirfd);
  if (f == nullptr) {
    return kerr_t<Vnode*>(KError::Inval); /* EBADF */
  }
  Vnode* dir = f->path_node();
  if (dir == nullptr || dir->kind() != VnodeKind::Dir) {
    return kerr_t<Vnode*>(KError::Inval); /* ENOTDIR */
  }
  return dir;
}

KStatus sys_mkdir(TrapFrame* tf, int dirfd, uintptr_t path_uaddr,
                  uint32_t mode) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr(KError::Fault);
  }
  auto base = path_base(dirfd, path);
  if (!base) {
    return kerr(base.error());
  }
  return Process::current->fds.mkdir(path, *base, mode);
}

int64_t sys_mknodat(TrapFrame* tf, int dirfd, uintptr_t path_uaddr,
                    uint32_t mode, uint32_t dev) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  uint32_t type = mode & VFS_S_IFMT;
  if (type != VFS_S_IFIFO && type != VFS_S_IFCHR && type != VFS_S_IFBLK) {
    return -DAVEOS_EINVAL;
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return -DAVEOS_EFAULT;
  }
  auto base = path_base(dirfd, path);
  if (!base) {
    return base.error() == KError::Fault ? -DAVEOS_EFAULT : -DAVEOS_EINVAL;
  }
  return mk_errno(Process::current->fds.mknod(path, *base, mode, dev));
}

KStatus sys_unlink(TrapFrame* tf, int dirfd, uintptr_t path_uaddr, int flags) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr(KError::Fault);
  }
  auto base = path_base(dirfd, path);
  if (!base) {
    return kerr(base.error());
  }
  return Process::current->fds.unlinkat(path, *base, flags);
}

KStatus sys_chdir(TrapFrame* tf, uintptr_t path_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr(KError::Fault);
  }
  return Process::current->fds.chdir(path);
}

KStatus sys_mount(TrapFrame* tf, uintptr_t source_uaddr, uintptr_t target_uaddr,
                  uintptr_t fstype_uaddr, uint64_t flags, uintptr_t data) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  if (!Ns::administers(Ns::current_mnt())) return kerr(KError::Perm);
  char source[VFS_NAME_MAX];
  char target[VFS_NAME_MAX];
  char fstype[64];
  if (!UAccess::copyinstr(source, source_uaddr, sizeof(source)) ||
      !UAccess::copyinstr(target, target_uaddr, sizeof(target))) {
    return kerr(KError::Fault);
  }
  std::string_view type_sv{};
  if (fstype_uaddr != 0) {
    if (!UAccess::copyinstr(fstype, fstype_uaddr, sizeof(fstype))) {
      return kerr(KError::Fault);
    }
    type_sv = fstype;
  }
  // The block device and loop registries are host-wide.
  if (Ns::current_user() != Ns::init_user() && !(flags & DAVEOS_MS_BIND) &&
      type_sv != "bind" && type_sv != "tmpfs" && type_sv != "ramfs") {
    return kerr(KError::Perm);
  }
  return vfs.sys_mount(source, target, type_sv, flags, data,
                       Process::current->fds.cwd());
}

KStatus sys_umount(TrapFrame* tf, uintptr_t target_uaddr, int flags) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  if (!Ns::administers(Ns::current_mnt())) return kerr(KError::Perm);
  char target[VFS_NAME_MAX];
  if (!UAccess::copyinstr(target, target_uaddr, sizeof(target))) {
    return kerr(KError::Fault);
  }
  return vfs.sys_umount(target, flags, Process::current->fds.cwd());
}

KStatus sys_statfs(TrapFrame* tf, uintptr_t path_uaddr, uintptr_t buf_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr(KError::Fault);
  }
  DaveOsStatFs st{};
  if (auto s = vfs.statfs(path, &st, Process::current->fds.cwd()); !s) {
    return s;
  }
  if (!UAccess::copyout(buf_uaddr, &st, sizeof(st))) {
    return kerr(KError::Fault);
  }
  return kok();
}

KStatus sys_getcwd(TrapFrame* tf, uintptr_t buf_uaddr, uint64_t buflen) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.getcwd(buf_uaddr, static_cast<size_t>(buflen));
}

KResult<int> sys_opendir(TrapFrame* tf, uintptr_t path_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr_t<int>(KError::Fault);
  }
  return Process::current->fds.opendir(path);
}

KResult<int64_t> sys_readdir(TrapFrame* tf, int64_t fd, uintptr_t entry_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return Process::current->fds.readdir(static_cast<int>(fd), entry_uaddr);
}

KResult<int64_t> sys_getdents64(TrapFrame* tf, int64_t fd, uintptr_t buf_uaddr,
                               size_t count) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return Process::current->fds.getdents64(static_cast<int>(fd), buf_uaddr,
                                          count);
}

KStatus sys_closedir(TrapFrame* tf, int64_t fd) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.closedir(static_cast<int>(fd));
}

KStatus sys_rename(TrapFrame* tf, int from_dirfd, uintptr_t from_uaddr,
                   int to_dirfd, uintptr_t to_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  char from[VFS_NAME_MAX];
  char to[VFS_NAME_MAX];
  if (!UAccess::copyinstr(from, from_uaddr, sizeof(from)) ||
      !UAccess::copyinstr(to, to_uaddr, sizeof(to))) {
    return kerr(KError::Fault);
  }
  auto from_base = path_base(from_dirfd, from);
  auto to_base = path_base(to_dirfd, to);
  if (!from_base) {
    return kerr(from_base.error());
  }
  if (!to_base) {
    return kerr(to_base.error());
  }
  return Process::current->fds.rename(from, *from_base, to, *to_base);
}

KStatus sys_renameat2(TrapFrame* tf, int from_dirfd, uintptr_t from_uaddr,
                      int to_dirfd, uintptr_t to_uaddr, int flags) {
  constexpr int kRenameNoreplace = 1;
  constexpr int kRenameExchange = 2;
  constexpr int kRenameWhiteout = 4;
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  if ((flags & ~(kRenameNoreplace | kRenameExchange | kRenameWhiteout)) != 0 ||
      (flags & kRenameWhiteout) != 0 ||
      ((flags & kRenameNoreplace) != 0 && (flags & kRenameExchange) != 0)) {
    return kerr(KError::Inval);
  }
  char from[VFS_NAME_MAX];
  char to[VFS_NAME_MAX];
  if (!UAccess::copyinstr(from, from_uaddr, sizeof(from)) ||
      !UAccess::copyinstr(to, to_uaddr, sizeof(to))) {
    return kerr(KError::Fault);
  }
  auto from_base = path_base(from_dirfd, from);
  auto to_base = path_base(to_dirfd, to);
  if (!from_base) {
    return kerr(from_base.error());
  }
  if (!to_base) {
    return kerr(to_base.error());
  }
  if ((flags & kRenameNoreplace) != 0) {
    if (vfs.lookup(to, *to_base, false)) {
      return kerr(KError::Exist);
    }
  }
  if ((flags & kRenameExchange) != 0) {
    if (!vfs.lookup(from, *from_base, false) ||
        !vfs.lookup(to, *to_base, false)) {
      return kerr(KError::NotFound);
    }
    char tmp[VFS_NAME_MAX];
    const char* slash = nullptr;
    for (const char* p = to; *p != '\0'; p++) {
      if (*p == '/') {
        slash = p;
      }
    }
    int n = 0;
    if (slash != nullptr) {
      size_t prefix = static_cast<size_t>(slash - to + 1);
      if (prefix + 20 >= sizeof(tmp)) {
        return kerr(KError::Inval);
      }
      memcpy(tmp, to, prefix);
      n = static_cast<int>(prefix);
    }
    tmp[n++] = '.';
    tmp[n++] = 'r';
    tmp[n++] = 'n';
    tmp[n++] = 'x';
    uint32_t salt = static_cast<uint32_t>(timer.count());
    for (int i = 0; i < 8; i++) {
      tmp[n++] = "0123456789abcdef"[(salt >> (i * 4)) & 0xf];
    }
    tmp[n] = '\0';
    KStatus st = Process::current->fds.rename(from, *from_base, tmp, *to_base);
    if (!st) {
      return st;
    }
    st = Process::current->fds.rename(to, *to_base, from, *from_base);
    if (!st) {
      (void)Process::current->fds.rename(tmp, *to_base, from, *from_base);
      return st;
    }
    return Process::current->fds.rename(tmp, *to_base, to, *to_base);
  }
  return Process::current->fds.rename(from, *from_base, to, *to_base);
}

KStatus sys_fs_status(TrapFrame* tf, uintptr_t path_uaddr, int follow,
                      uintptr_t status_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr(KError::Fault);
  }
  return Process::current->fds.status(path, follow != 0, status_uaddr);
}

KStatus sys_fs_descriptor_status(TrapFrame* tf, int64_t fd,
                                 uintptr_t status_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.fstatus(static_cast<int>(fd), status_uaddr);
}

KStatus sys_symlink(TrapFrame* tf, uintptr_t target_uaddr, int dirfd,
                    uintptr_t link_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  char target[VFS_NAME_MAX];
  char link[VFS_NAME_MAX];
  if (!UAccess::copyinstr(target, target_uaddr, sizeof(target)) ||
      !UAccess::copyinstr(link, link_uaddr, sizeof(link))) {
    return kerr(KError::Fault);
  }
  /* The target text is stored as is; only the link name is resolved. */
  auto base = path_base(dirfd, link);
  if (!base) {
    return kerr(base.error());
  }
  return Process::current->fds.symlink(target, link, *base);
}

KResult<int64_t> sys_readlink(TrapFrame* tf, int dirfd, uintptr_t path_uaddr,
                              uintptr_t buf_uaddr, uint64_t buflen) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr_t<int64_t>(KError::Fault);
  }
  auto base = path_base(dirfd, path);
  if (!base) {
    return kerr_t<int64_t>(base.error());
  }
  return Process::current->fds.readlink(path, buf_uaddr,
                                        static_cast<size_t>(buflen), *base);
}

KStatus sys_hardlink(TrapFrame* tf, int target_dirfd, uintptr_t target_uaddr,
                     int link_dirfd, uintptr_t link_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  char target[VFS_NAME_MAX];
  char link[VFS_NAME_MAX];
  if (!UAccess::copyinstr(target, target_uaddr, sizeof(target)) ||
      !UAccess::copyinstr(link, link_uaddr, sizeof(link))) {
    return kerr(KError::Fault);
  }
  auto target_base = path_base(target_dirfd, target);
  auto link_base = path_base(link_dirfd, link);
  if (!target_base) {
    return kerr(target_base.error());
  }
  if (!link_base) {
    return kerr(link_base.error());
  }
  return Process::current->fds.hardlink(target, *target_base, link,
                                        *link_base);
}

KStatus sys_chmod(TrapFrame* tf, int dirfd, uintptr_t path_uaddr, uint32_t mode,
                  int follow) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr(KError::Fault);
  }
  auto base = path_base(dirfd, path);
  if (!base) {
    return kerr(base.error());
  }
  return Process::current->fds.chmod(path, mode, follow != 0, *base);
}

/* uid/gid of 0xffffffff leave that field unchanged (POSIX chown -1). */
KStatus sys_chown(TrapFrame* tf, int dirfd, uintptr_t path_uaddr, uint32_t uid,
                  uint32_t gid, int follow) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  /* Linux-like: only root may change ownership. */
  if (Process::current->euid() != 0) {
    return kerr(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr(KError::Fault);
  }
  auto base = path_base(dirfd, path);
  if (!base) {
    return kerr(base.error());
  }
  return Process::current->fds.chown(path, uid, gid, follow != 0, *base);
}

KStatus sys_set_mtime(TrapFrame* tf, uintptr_t path_uaddr,
                      uintptr_t ns_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr || ns_uaddr == 0) {
    return kerr(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr(KError::Fault);
  }
  int64_t ns = 0;
  if (!UAccess::copyin(&ns, ns_uaddr, sizeof(ns))) {
    return kerr(KError::Fault);
  }
  return Process::current->fds.set_mtime(path, ns);
}

KStatus sys_pipe(TrapFrame* tf, uintptr_t fds_uaddr, int flags) {
  if (!trap_from_el0(tf) || Process::current == nullptr || fds_uaddr == 0) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.pipe(fds_uaddr, flags);
}

/* Channel name of a subspace pipe. See DAVEOS_SYS_PIPE_CHAN. */
KResult<int64_t> sys_pipe_chan(int fd, uintptr_t buf, size_t cap) {
  if (Process::current == nullptr || buf == 0 || cap == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  File* f = Process::current->fds.file(fd);
  Pipe* pipe = f != nullptr ? f->pipe() : nullptr;
  if (pipe == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  char name[96];
  if (!pipe->copy_channel_name(name, sizeof(name))) {
    return kerr_t<int64_t>(KError::Notsup);
  }
  size_t n = std::strlen(name);
  if (n + 1 > cap) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (!UAccess::copyout(buf, name, n + 1)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return static_cast<int64_t>(n);
}

/* Slot count and slot size. See DAVEOS_SYS_PIPE_GEOMETRY. */
struct PipeGeomArg {
  int32_t num_slots;
  int32_t slot_size;
};

KResult<int64_t> sys_pipe_geometry(int fd, uintptr_t user, int set) {
  if (Process::current == nullptr || user == 0 || (set != 0 && set != 1)) {
    return kerr_t<int64_t>(KError::Inval);
  }
  PipeGeomArg g{};
  if (!UAccess::copyin(&g, user, sizeof(g))) {
    return kerr_t<int64_t>(KError::Fault);
  }
  File* f = Process::current->fds.file(fd);
  if (f == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  Pipe* ends[2] = {};
  int nends = 0;
  if (Pipe* pipe = f->pipe()) {
    ends[nends++] = pipe;
  } else if (UnixSock* sock = f->unix_sock()) {
    if (Pipe* out = sock->outbound()) {
      ends[nends++] = out;
    }
    if (Pipe* in = sock->inbound(); in != nullptr && in != ends[0]) {
      ends[nends++] = in;
    }
  }
  if (nends == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (set == 1) {
    for (int i = 0; i < nends; i++) {
      if (auto st = ends[i]->reshape(g.num_slots, g.slot_size); !st) {
        return kerr_t<int64_t>(st.error());
      }
    }
  }
  int slots = 0;
  int64_t slot_size = 0;
  if (!ends[0]->copy_geometry(&slots, &slot_size)) {
    return kerr_t<int64_t>(KError::Notsup);
  }
  g.num_slots = slots;
  g.slot_size = static_cast<int32_t>(slot_size);
  if (!UAccess::copyout(user, &g, sizeof(g))) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return int64_t{0};
}

/* Reliable subspace slot for a pipe write end. See DAVEOS_SYS_PIPE_BUF. */
KResult<int64_t> sys_pipe_buf(TrapFrame* tf, int fd, size_t size,
                              uintptr_t cap_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  NonblockIoScope nonblock(fd);
  /* Pin the file: get_buffer can sleep waiting for a channel slot, and a
   * sibling thread may close the descriptor meanwhile. */
  KRefPtr<File> fref = Process::current->fds.file_ref(fd);
  File* f = fref.get();
  if (f == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  int acc = f->status_flags() & VFS_O_ACCMODE;
  Pipe* pipe = f->pipe();
  if (pipe != nullptr && acc == VFS_O_RDONLY) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (pipe == nullptr) {
    if (UnixSock* sock = f->unix_sock()) {
      pipe = sock->outbound();
    }
  }
  if (pipe == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  uint64_t cap = 0;
  auto got = pipe->get_buffer(size, &cap);
  if (!got) {
    return kerr_t<int64_t>(got.error());
  }
  if (cap_uaddr != 0 &&
      !UAccess::copyout(cap_uaddr, &cap, sizeof(cap))) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return static_cast<int64_t>(*got);
}

KResult<int> sys_inotify_init1(TrapFrame* tf, uint32_t flags) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  return Process::current->fds.inotify_init1(flags);
}

KResult<int> sys_inotify_add_watch(TrapFrame* tf, int fd, uintptr_t path_uaddr,
                                  uint32_t mask) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr_t<int>(KError::Fault);
  }
  return Process::current->fds.inotify_add_watch(fd, path, mask);
}

KStatus sys_inotify_rm_watch(TrapFrame* tf, int fd, int wd) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.inotify_rm_watch(fd, wd);
}

KResult<int> sys_eventfd(TrapFrame* tf, uint64_t initval, uint32_t flags) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  return Process::current->fds.eventfd(initval, flags);
}

KResult<int> sys_timerfd_create(TrapFrame* tf, int clockid, uint32_t flags) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  return Process::current->fds.timerfd_create(clockid, flags);
}

KStatus sys_timerfd_settime(TrapFrame* tf, int fd, int flags,
                            uintptr_t new_uaddr, uintptr_t old_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.timerfd_settime(fd, flags, new_uaddr,
                                               old_uaddr);
}

KStatus sys_timerfd_gettime(TrapFrame* tf, int fd, uintptr_t curr_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.timerfd_gettime(fd, curr_uaddr);
}

KResult<int> sys_poll(TrapFrame* tf, uintptr_t ufds, unsigned nfds,
                      int timeout_ms) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  return Process::current->fds.poll(ufds, nfds, timeout_ms);
}

KResult<int> sys_select(TrapFrame* tf, int nfds, uintptr_t read_uaddr,
                        uintptr_t write_uaddr, uintptr_t except_uaddr,
                        uintptr_t tv_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  return Process::current->fds.select(nfds, read_uaddr, write_uaddr,
                                      except_uaddr, tv_uaddr);
}

KResult<int> sys_epoll_create1(TrapFrame* tf, uint32_t flags) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  return Process::current->fds.epoll_create1(flags);
}

KStatus sys_epoll_ctl(TrapFrame* tf, int epfd, int op, int fd,
                      uintptr_t event_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.epoll_ctl(epfd, op, fd, event_uaddr);
}

KResult<int> sys_epoll_wait(TrapFrame* tf, int epfd, uintptr_t events_uaddr,
                            int maxevents, int timeout_ms) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  return Process::current->fds.epoll_wait(epfd, events_uaddr, maxevents,
                                          timeout_ms);
}

KStatus sys_sendfd(TrapFrame* tf, int pipe_fd, int fd) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.sendfd(pipe_fd, fd);
}

KResult<int> sys_recvfd(TrapFrame* tf, int pipe_fd) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  return Process::current->fds.recvfd(pipe_fd);
}

KStatus sys_setsockopt(TrapFrame* tf, int fd, int level, int optname,
                       uintptr_t optval, uint32_t optlen) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.setsockopt(fd, level, optname, optval, optlen);
}

KStatus sys_getsockopt(TrapFrame* tf, int fd, int level, int optname,
                       uintptr_t optval, uintptr_t optlen_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.getsockopt(fd, level, optname, optval,
                                          optlen_uaddr);
}

KStatus sys_getsockname(TrapFrame* tf, int fd, uintptr_t addr_uaddr,
                        uintptr_t addrlen_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.getsockname(fd, addr_uaddr, addrlen_uaddr);
}

KStatus sys_getpeername(TrapFrame* tf, int fd, uintptr_t addr_uaddr,
                        uintptr_t addrlen_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.getpeername(fd, addr_uaddr, addrlen_uaddr);
}

/* Guest ABI: write current time in microseconds to *out_addr. */
int64_t sys_time_us(TrapFrame* tf, uintptr_t out_addr, bool realtime) {
  uint64_t ns = realtime ? timer.realtime_ns() : timer.monotonic_ns();
  int64_t value = static_cast<int64_t>(ns / 1000ull);

  if (!trap_from_el0(tf)) {
    if (out_addr == 0) {
      return -DAVEOS_EINVAL;
    }
    *reinterpret_cast<int64_t*>(out_addr) = value;
    return 0;
  }
  if (!UAccess::copyout(out_addr, &value, sizeof(value))) {
    return -DAVEOS_EFAULT;
  }
  return 0;
}

int64_t sys_monotonic_time(TrapFrame* tf, uintptr_t out_addr) {
  return sys_time_us(tf, out_addr, false);
}

int64_t sys_realtime_time(TrapFrame* tf, uintptr_t out_addr) {
  return sys_time_us(tf, out_addr, true);
}

/* POSIX clock_gettime: copy struct timespec (tv_sec, tv_nsec). */
KStatus sys_clock_gettime(TrapFrame* tf, int clockid, uintptr_t tp_uaddr) {
  if (tp_uaddr == 0) {
    return kerr(KError::Fault);
  }
  uint64_t ns = 0;
  if (clockid == 0 || clockid == 5) { /* REALTIME / REALTIME_COARSE */
    ns = timer.realtime_ns();
  } else if (clockid == 1 || clockid == 4 || clockid == 6) {
    /* MONOTONIC, MONOTONIC_RAW and MONOTONIC_COARSE. DaveOS does not
     * discipline the hardware counter; RAW has the same rate as MONOTONIC. */
    ns = Ns::apply_monotonic(timer.monotonic_ns());
  } else if (clockid == 2 || clockid == 3) { /* PROCESS / THREAD_CPUTIME_ID */
    if (!trap_from_el0(tf) || scheduler.current == nullptr ||
        scheduler.current->proc == nullptr) {
      return kerr(KError::Inval);
    }
    ns = scheduler.current_cpu_time_ns(clockid == 2);
  } else if (clockid == 7) { /* CLOCK_BOOTTIME */
    ns = Ns::apply_boottime(timer.monotonic_ns());
  } else {
    return kerr(KError::Inval);
  }
  if (clockid == 5 || clockid == 6) {
    ns -= ns % Scheduler::kCpuTickNs;
  }
  struct {
    int64_t tv_sec;
    int64_t tv_nsec;
  } ts;
  ts.tv_sec = static_cast<int64_t>(ns / 1000000000ull);
  ts.tv_nsec = static_cast<int64_t>(ns % 1000000000ull);
  if (!trap_from_el0(tf)) {
    *reinterpret_cast<decltype(ts)*>(tp_uaddr) = ts;
    return kok();
  }
  if (!UAccess::copyout(tp_uaddr, &ts, sizeof(ts))) {
    return kerr(KError::Fault);
  }
  return kok();
}

/* gettimeofday: struct timeval { time_t tv_sec; long tv_usec; }; tz ignored. */
KStatus sys_gettimeofday(TrapFrame* tf, uintptr_t tv_uaddr, uintptr_t tz_uaddr) {
  (void)tz_uaddr;
  if (tv_uaddr == 0) {
    return kerr(KError::Fault);
  }
  uint64_t ns = timer.realtime_ns();
  struct {
    int64_t tv_sec;
    int64_t tv_usec;
  } tv;
  tv.tv_sec = static_cast<int64_t>(ns / 1000000000ull);
  tv.tv_usec = static_cast<int64_t>((ns % 1000000000ull) / 1000ull);
  if (!trap_from_el0(tf)) {
    *reinterpret_cast<decltype(tv)*>(tv_uaddr) = tv;
    return kok();
  }
  if (!UAccess::copyout(tv_uaddr, &tv, sizeof(tv))) {
    return kerr(KError::Fault);
  }
  return kok();
}

KStatus sys_clock_getres(TrapFrame* tf, int clockid, uintptr_t res_uaddr) {
  const bool tick_clock = clockid == 2 || clockid == 3 || clockid == 5 || clockid == 6;
  if (clockid < 0 || clockid > 7) {
    return kerr(KError::Inval);
  }
  if (res_uaddr == 0) {
    return kok();
  }
  uint64_t freq = timer.freq();
  if (freq == 0) {
    freq = 1;
  }
  uint64_t res_ns = tick_clock ? Scheduler::kCpuTickNs : 1000000000ull / freq;
  if (res_ns == 0) {
    res_ns = 1;
  }
  struct {
    int64_t tv_sec;
    int64_t tv_nsec;
  } ts;
  ts.tv_sec = 0;
  ts.tv_nsec = static_cast<int64_t>(res_ns);
  if (!trap_from_el0(tf)) {
    *reinterpret_cast<decltype(ts)*>(res_uaddr) = ts;
    return kok();
  }
  if (!UAccess::copyout(res_uaddr, &ts, sizeof(ts))) {
    return kerr(KError::Fault);
  }
  return kok();
}

/* CLOCK_REALTIME only: step the wall-clock offset (realtime = mono + offset). */
KStatus sys_clock_settime(TrapFrame* tf, int clockid, uintptr_t tp_uaddr) {
  if (clockid != 0) { /* CLOCK_REALTIME */
    return kerr(KError::Inval);
  }
  if (trap_from_el0(tf) &&
      (Process::current == nullptr || Process::current->euid() != 0)) {
    return kerr(KError::Perm);
  }
  if (tp_uaddr == 0) {
    return kerr(KError::Fault);
  }
  struct {
    int64_t tv_sec;
    int64_t tv_nsec;
  } ts;
  if (!trap_from_el0(tf)) {
    ts = *reinterpret_cast<decltype(ts)*>(tp_uaddr);
  } else if (!UAccess::copyin(&ts, tp_uaddr, sizeof(ts))) {
    return kerr(KError::Fault);
  }
  if (ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000ll || ts.tv_sec < 0) {
    return kerr(KError::Inval);
  }
  int64_t want_ns = ts.tv_sec * 1000000000ll + ts.tv_nsec;
  int64_t mono = static_cast<int64_t>(timer.monotonic_ns());
  timer.set_wall_offset_ns(want_ns - mono);
  return kok();
}

/* settimeofday: struct timeval; timezone ignored. Root only from EL0. */
KStatus sys_settimeofday(TrapFrame* tf, uintptr_t tv_uaddr, uintptr_t tz_uaddr) {
  (void)tz_uaddr;
  if (trap_from_el0(tf) &&
      (Process::current == nullptr || Process::current->euid() != 0)) {
    return kerr(KError::Perm);
  }
  if (tv_uaddr == 0) {
    return kok();
  }
  struct {
    int64_t tv_sec;
    int64_t tv_usec;
  } tv;
  if (!trap_from_el0(tf)) {
    tv = *reinterpret_cast<decltype(tv)*>(tv_uaddr);
  } else if (!UAccess::copyin(&tv, tv_uaddr, sizeof(tv))) {
    return kerr(KError::Fault);
  }
  if (tv.tv_usec < 0 || tv.tv_usec >= 1000000ll || tv.tv_sec < 0) {
    return kerr(KError::Inval);
  }
  int64_t want_ns = tv.tv_sec * 1000000000ll + tv.tv_usec * 1000ll;
  int64_t mono = static_cast<int64_t>(timer.monotonic_ns());
  timer.set_wall_offset_ns(want_ns - mono);
  return kok();
}

/* cpu = this CPU's index, node = 0. */
KStatus sys_getcpu(TrapFrame* tf, uintptr_t cpu_uaddr, uintptr_t node_uaddr,
                   uintptr_t /*cache*/) {
  unsigned id = this_cpu()->index;
  unsigned zero = 0;
  if (cpu_uaddr != 0) {
    if (!trap_from_el0(tf)) {
      *reinterpret_cast<unsigned*>(cpu_uaddr) = id;
    } else if (!UAccess::copyout(cpu_uaddr, &id, sizeof(id))) {
      return kerr(KError::Fault);
    }
  }
  if (node_uaddr != 0) {
    if (!trap_from_el0(tf)) {
      *reinterpret_cast<unsigned*>(node_uaddr) = zero;
    } else if (!UAccess::copyout(node_uaddr, &zero, sizeof(zero))) {
      return kerr(KError::Fault);
    }
  }
  return kok();
}

uint32_t timespec_to_ticks(const struct timespec* ts) {
  if (ts == nullptr || ts->tv_sec < 0 || ts->tv_nsec < 0 ||
      ts->tv_nsec >= 1000000000) {
    return 0;
  }
  uint64_t ticks = static_cast<uint64_t>(ts->tv_sec) * 100u;
  ticks += static_cast<uint64_t>(ts->tv_nsec) / 10000000u; /* 10 ms per tick */
  if (ticks == 0 && (ts->tv_sec != 0 || ts->tv_nsec != 0)) {
    ticks = 1;
  }
  if (ticks > 0xffffffffu) {
    ticks = 0xffffffffu;
  }
  return static_cast<uint32_t>(ticks);
}

uint32_t sys_sleep_ticks(TrapFrame* tf, uintptr_t ts_addr) {
  struct timespec ts;
  if (!trap_from_el0(tf)) {
    return timespec_to_ticks(reinterpret_cast<const struct timespec*>(ts_addr));
  }
  if (!UAccess::copyin(&ts, ts_addr, sizeof(ts))) {
    return 0;
  }
  return timespec_to_ticks(&ts);
}

int64_t sys_sleep_for_ticks(TrapFrame* tf, uint32_t ticks, uintptr_t rem_uaddr,
                            bool write_remaining) {
  if (ticks == 0) {
    return 0;
  }
  if (!trap_from_el0(tf)) {
    scheduler.delay(ticks);
    return 0;
  }
  uint32_t target_tick = scheduler.ticks + ticks;
  int64_t result = 0;
  for (;;) {
    bool kicked = false;
    {
      IrqSave lock;
      kicked = scheduler.current->kicked != 0;
      scheduler.current->kicked = 0;
      if (kicked) {
        scheduler.current->kick_eintr = 1;
      }
    }
    if (kicked || Process::has_actionable_signal()) {
      scheduler.unpark_current();
      if (write_remaining && rem_uaddr != 0) {
        int32_t rem = static_cast<int32_t>(target_tick - scheduler.ticks);
        if (rem < 0) {
          rem = 0;
        }
        struct timespec rem_ts{};
        rem_ts.tv_sec = static_cast<time_t>(rem / 100);
        rem_ts.tv_nsec = static_cast<long>(rem % 100) * 10000000L;
        (void)UAccess::copyout(rem_uaddr, &rem_ts, sizeof(rem_ts));
      }
      result = -DAVEOS_EINTR;
      break;
    }
    int32_t rem = static_cast<int32_t>(target_tick - scheduler.ticks);
    if (rem <= 0) {
      scheduler.unpark_current();
      result = 0;
      break;
    }
    bool park_now = false;
    {
      IrqSave lock;
      rem = static_cast<int32_t>(target_tick - scheduler.ticks);
      if (rem > 0 && scheduler.current->kicked == 0 &&
          !Process::has_actionable_signal()) {
        scheduler.sleep_current(static_cast<uint32_t>(rem));
        park_now = true;
      }
    }
    if (park_now) {
      thread_block();
    }
  }
  if (scheduler.current != nullptr) {
    IrqSave lock;
    scheduler.current->sp = tf;
  }
  return result;
}

constexpr size_t kSubspaceWireMax = 16384;

KResult<int64_t> install_subspace_fds(std::vector<KRefPtr<File>>* files,
                                      uintptr_t fds_uaddr, size_t fds_cap) {
  if (Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (fds_cap > subspace::kMaxRpcFds) {
    fds_cap = subspace::kMaxRpcFds;
  }
  size_t n = files->size();
  if (n > fds_cap) {
    n = fds_cap;
  }
  for (size_t i = 0; i < n; i++) {
    File* raw = (*files)[i].release();
    if (raw == nullptr) {
      return kerr_t<int64_t>(KError::Inval);
    }
    auto installed = Process::current->fds.adopt_file(raw);
    if (!installed) {
      return kerr_t<int64_t>(installed.error());
    }
    int fd = *installed;
    if (fds_uaddr != 0) {
      if (!UAccess::copyout(fds_uaddr + i * sizeof(int), &fd, sizeof(fd))) {
        return kerr_t<int64_t>(KError::Fault);
      }
    }
  }
  return static_cast<int64_t>(n);
}

/*
 * SUBSPACE_OPEN: run Init.
 *   x0=resp_buf, x1=resp_cap, x2=fds_out (int*), x3=fds_cap
 * Returns session_id (>=0) or -1.
 */
KResult<int64_t> sys_subspace_open(TrapFrame* tf, uintptr_t resp_uaddr,
                                   size_t resp_cap, uintptr_t fds_uaddr,
                                   size_t fds_cap) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  /*
   * Phaser Request/Response + wire exceed the 32 KiB kstack. Serialize through
   * heap scratch (Server::call is single-flight via call_lock_).
   */
  auto* req = new (std::nothrow) subspace::phaser::Request();
  auto* resp = new (std::nothrow) subspace::phaser::Response();
  auto* files = new (std::nothrow) std::vector<KRefPtr<File>>();
  auto* wire =
      new (std::nothrow) subspace::ServerWire<subspace::DynamicServerWireBuffers>();
  if (req == nullptr || resp == nullptr || files == nullptr || wire == nullptr) {
    delete req;
    delete resp;
    delete files;
    delete wire;
    return kerr_t<int64_t>(KError::Nomem);
  }
  (void)req->mutable_init();
  KResult<int64_t> out = kerr_t<int64_t>(KError::Inval);
  if (auto st = subspace::Server::instance().call(*req, resp, files); !st) {
    out = kerr_t<int64_t>(st.error());
  } else {
    auto n = wire->Serialize(*resp);
    if (!n) {
      out = kerr_t<int64_t>(KError::Nomem);
    } else if (*n > resp_cap) {
      out = kerr_t<int64_t>(KError::Nomem);
    } else if (*n != 0 &&
               !UAccess::copyout(resp_uaddr, wire->Payload(), *n)) {
      out = kerr_t<int64_t>(KError::Fault);
    } else if (auto st = install_subspace_fds(files, fds_uaddr, fds_cap); !st) {
      out = kerr_t<int64_t>(st.error());
    } else {
      out = resp->has_init() ? resp->init().session_id() : int64_t{-1};
    }
  }
  delete req;
  delete resp;
  delete files;
  delete wire;
  return out;
}

/*
 * SUBSPACE_CALL: serialized Request -> Response + FDs.
 *   x0=req, x1=req_len, x2=resp, x3=resp_cap, x4=fds_out, x5=fds_cap
 * Returns number of FDs installed, or -1.
 */
KResult<int64_t> sys_subspace_call(TrapFrame* tf, uintptr_t req_uaddr,
                                   size_t req_len, uintptr_t resp_uaddr,
                                   size_t resp_cap, uintptr_t fds_uaddr,
                                   size_t fds_cap) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (req_len == 0 || req_len > kSubspaceWireMax) {
    return kerr_t<int64_t>(KError::Inval);
  }
  auto* req_wire = new (std::nothrow) char[kSubspaceWireMax];
  auto* req = new (std::nothrow) subspace::phaser::Request();
  auto* resp = new (std::nothrow) subspace::phaser::Response();
  auto* files = new (std::nothrow) std::vector<KRefPtr<File>>();
  auto* wire =
      new (std::nothrow) subspace::ServerWire<subspace::DynamicServerWireBuffers>();
  if (req_wire == nullptr || req == nullptr || resp == nullptr ||
      files == nullptr || wire == nullptr) {
    delete[] req_wire;
    delete req;
    delete resp;
    delete files;
    delete wire;
    return kerr_t<int64_t>(KError::Nomem);
  }
  KResult<int64_t> out = kerr_t<int64_t>(KError::Inval);
  if (!UAccess::copyin(req_wire, req_uaddr, req_len)) {
    out = kerr_t<int64_t>(KError::Fault);
  } else if (!subspace::ServerWire<subspace::DynamicServerWireBuffers>::Decode(
                  req_wire, req_len, *req)) {
    out = kerr_t<int64_t>(KError::Inval);
  } else if (auto st = subspace::Server::instance().call(*req, resp, files);
             !st) {
    out = kerr_t<int64_t>(st.error());
  } else {
    auto n = wire->Serialize(*resp);
    if (!n) {
      out = kerr_t<int64_t>(KError::Nomem);
    } else if (*n > resp_cap) {
      out = kerr_t<int64_t>(KError::Nomem);
    } else if (*n != 0 &&
               !UAccess::copyout(resp_uaddr, wire->Payload(), *n)) {
      out = kerr_t<int64_t>(KError::Fault);
    } else {
      out = install_subspace_fds(files, fds_uaddr, fds_cap);
    }
  }
  delete[] req_wire;
  delete req;
  delete resp;
  delete files;
  delete wire;
  return out;
}

KStatus sys_subspace_close(TrapFrame* tf, int64_t /*session_id*/) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  /* Session teardown is a later hardening step. */
  return kok();
}

/*
 * Bodies with large locals stay out of syscall_dispatch(). Its frame sits under
 * every syscall on a THREAD_KSTACK_SIZE stack, and each case's locals add to
 * it, so a path buffer there is paid for by exec and Subspace calls too.
 */
int64_t sys_init_module(TrapFrame* tf, int64_t a0) {
  if (kSafetyBuild) {
    return -DAVEOS_EPERM;
  }
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  if (!Ns::capable(Ns::init_user(), Ns::kCapSysModule))
    return -DAVEOS_EPERM;
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, static_cast<uintptr_t>(a0), sizeof(path))) {
    return -DAVEOS_EINVAL;
  }
  return kresult_to_errno(Kmod::load_path(path));
}

int64_t sys_uname(TrapFrame* tf, uintptr_t buf_uaddr) {
  if (!trap_from_el0(tf)) {
    return -DAVEOS_EINVAL;
  }
  /* Layout matches libc <sys/utsname.h> (DAVE_UTSNAME_LENGTH fields). */
  struct DaveUtsname {
    char sysname[DAVE_UTSNAME_LENGTH];
    char nodename[DAVE_UTSNAME_LENGTH];
    char release[DAVE_UTSNAME_LENGTH];
    char version[DAVE_UTSNAME_LENGTH];
    char machine[DAVE_UTSNAME_LENGTH];
  } u{};
  auto fill = [](char* dst, const char* src) {
    size_t i = 0;
    for (; src[i] != '\0' && i + 1 < DAVE_UTSNAME_LENGTH; i++) {
      dst[i] = src[i];
    }
    dst[i] = '\0';
  };
  fill(u.sysname, Uts::sysname());
  fill(u.nodename, Uts::nodename());
  /* Linux applications parse the release as major.minor.patch. Keep the
   * native star name and report our own version, not a Linux feature level. */
  if (Process::current != nullptr && Process::current->linux_abi) {
    snprintf(u.release, sizeof(u.release), "%u.0.0-DaveOS", daveos_release_number());
  } else {
    fill(u.release, Uts::release());
  }
  fill(u.version, Uts::version());
  fill(u.machine, Uts::machine());
  if (!UAccess::copyout(buf_uaddr, &u, sizeof(u))) {
    return -DAVEOS_EINVAL;
  }
  return 0;
}

int64_t sys_getrusage(TrapFrame* tf, int who, uintptr_t buf_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  if (who != 0 && who != -1 && who != 1) {
    return -DAVEOS_EINVAL;
  }
  if (buf_uaddr == 0) {
    return -DAVEOS_EFAULT;
  }
  char ru[144]{};
  if (!UAccess::copyout(buf_uaddr, ru, sizeof(ru))) {
    return -DAVEOS_EFAULT;
  }
  return 0;
}

int64_t sys_wlan_join(TrapFrame* tf, uintptr_t ssid_uaddr, uintptr_t psk_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  if (Ns::current_net() != Ns::init_net()) return -DAVEOS_EPERM;
#ifdef DAVEOS_BOARD_RPI4
  DaveosWifiJoin args{};
  int64_t result = -DAVEOS_EFAULT;
  if (UAccess::copyinstr(args.ssid, ssid_uaddr, sizeof(args.ssid)) &&
      UAccess::copyinstr(args.psk, psk_uaddr, sizeof(args.psk))) {
#if DAVEOS_SERVICE_WIFI
    result = kstatus_to_errno(service_wifi_join(args));
#else
    result = kstatus_to_errno(Cyw43455::join_wpa2(args.ssid, args.psk));
#endif
  }
  explicit_bzero(&args, sizeof(args));
  return result;
#else
  (void)ssid_uaddr;
  (void)psk_uaddr;
  return -DAVEOS_ENOSYS;
#endif
}

int64_t sys_delete_module(TrapFrame* tf, uintptr_t name_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  if (!Ns::capable(Ns::init_user(), Ns::kCapSysModule))
    return -DAVEOS_EPERM;
  char name[64];
  if (!UAccess::copyinstr(name, name_uaddr, sizeof(name))) {
    return -DAVEOS_EINVAL;
  }
  return kstatus_to_errno(Kmod::unload(name));
}

int64_t sys_sethostname(TrapFrame* tf, uintptr_t name_uaddr, uint64_t len) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  if (!Ns::administers(Ns::current_uts())) {
    return -DAVEOS_EPERM;
  }
  char name[DAVE_UTSNAME_LENGTH];
  if (len >= sizeof(name)) {
    return -DAVEOS_EINVAL;
  }
  if (!UAccess::copyin(name, name_uaddr, len)) {
    return -DAVEOS_EFAULT;
  }
  name[len] = '\0';
  return kstatus_to_errno(Uts::set_nodename(name));
}

int64_t sys_netstat(TrapFrame* tf, int64_t a0, int64_t a1) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  if (Ns::current_net() != Ns::init_net()) return -DAVEOS_EPERM;
  int max = static_cast<int>(a1);
  if (max < 0 || max > 256) {
    return -DAVEOS_EINVAL;
  }
  if (!max) return 0;
  DaveOsSockInfo local[256];
  std::span<DaveOsSockInfo> rows{local, static_cast<size_t>(max)};
  size_t n = Tcp::snapshot(rows);
  if (n < rows.size()) n += Udp::snapshot(rows.subspan(n));
  if (n && !UAccess::copyout(static_cast<uintptr_t>(a0), local,
                             n * sizeof(DaveOsSockInfo))) {
    return -DAVEOS_EINVAL;
  }
  return n;
}

int64_t sys_statx(TrapFrame* tf, int64_t a0, int64_t a1, int64_t a2,
                  int64_t a4) {
  /* statx(dirfd, path, flags, mask, buf). The mask is advisory: the
   * result always carries the basic stats DaveWireStatus can supply. */
  constexpr uint64_t kAT_SYMLINK_NOFOLLOW = 0x100;
  constexpr uint64_t kAT_NO_AUTOMOUNT = 0x800;
  constexpr uint64_t kAT_EMPTY_PATH = 0x1000;
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  if ((a2 & ~(kAT_SYMLINK_NOFOLLOW | kAT_NO_AUTOMOUNT | kAT_EMPTY_PATH)) !=
      0) {
    return -DAVEOS_EINVAL;
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, static_cast<uintptr_t>(a1), sizeof(path))) {
    return -DAVEOS_EFAULT;
  }
  int dirfd = static_cast<int>(a0);
  uintptr_t buf = static_cast<uintptr_t>(a4);
  KStatus st;
  if (path[0] == '\0' && (a2 & kAT_EMPTY_PATH) != 0) {
    st = Process::current->fds.statx_fd(dirfd, buf);
  } else {
    auto base = path_base(dirfd, path);
    if (!base) {
      return kerror_to_errno(base.error());
    }
    st = Process::current->fds.statx_at(
        path, (a2 & kAT_SYMLINK_NOFOLLOW) == 0, buf, *base);
  }
  return kstatus_to_errno(st);
}

int64_t sys_newfstatat(TrapFrame* tf, int64_t a0, int64_t a1, int64_t a2,
                       int64_t a3) {
  constexpr int kAT_SYMLINK_NOFOLLOW = 0x100;
  constexpr int kAT_EMPTY_PATH = 0x1000;
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  int flags = static_cast<int>(a3);
  if ((flags & ~(kAT_SYMLINK_NOFOLLOW | kAT_EMPTY_PATH)) != 0) {
    return -DAVEOS_EINVAL;
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, static_cast<uintptr_t>(a1), sizeof(path))) {
    return -DAVEOS_EFAULT;
  }
  int dirfd = static_cast<int>(a0);
  uintptr_t buf = static_cast<uintptr_t>(a2);
  if (path[0] == '\0' && (flags & kAT_EMPTY_PATH) != 0) {
    return kstatus_to_errno(
        Process::current->fds.fstatus(dirfd, buf, /*linux_stat=*/true));
  }
  auto base = path_base(dirfd, path);
  if (!base) {
    return kerror_to_errno(base.error());
  }
  return kstatus_to_errno(Process::current->fds.status_at(
      path, (flags & kAT_SYMLINK_NOFOLLOW) == 0, buf, *base,
      /*linux_stat=*/true));
}

int64_t sys_faccessat(TrapFrame* tf, int64_t a0, int64_t a1, int64_t a2,
                      int64_t a3) {
  constexpr int kAT_SYMLINK_NOFOLLOW = 0x100;
  constexpr int kAT_EACCESS = 0x200;
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  int mode = static_cast<int>(a2);
  int flags = static_cast<int>(a3);
  if ((mode & ~7) != 0 ||
      (flags & ~(kAT_SYMLINK_NOFOLLOW | kAT_EACCESS)) != 0) {
    return -DAVEOS_EINVAL;
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, static_cast<uintptr_t>(a1), sizeof(path))) {
    return -DAVEOS_EFAULT;
  }
  auto base = path_base(static_cast<int>(a0), path);
  if (!base) {
    return kerror_to_errno(base.error());
  }
  DaveWireStatus wire{};
  if (auto st = vfs.status(path, (flags & kAT_SYMLINK_NOFOLLOW) == 0,
                           &wire, *base);
      !st) {
    return kstatus_to_errno(st);
  }
  if (mode == 0) {
    return 0;
  }
  uint32_t uid = (flags & kAT_EACCESS) != 0 ? Process::current->euid()
                                            : Process::current->uid();
  uint32_t gid = (flags & kAT_EACCESS) != 0 ? Process::current->egid()
                                            : Process::current->gid();
  uint32_t bits = wire.mode & 0777;
  uint32_t allowed = bits & 7;
  if (uid == wire.uid) {
    allowed = (bits >> 6) & 7;
  } else if (gid == wire.gid) {
    allowed = (bits >> 3) & 7;
  }
  if (uid == 0) {
    allowed |= 6; /* root may read and write */
    if ((bits & 0111) != 0) {
      allowed |= 1;
    }
  }
  if ((mode & allowed) != static_cast<uint32_t>(mode)) {
    return -DAVEOS_EACCES;
  }
  return 0;
}

int64_t sys_chroot(TrapFrame* tf, int64_t a0) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  if (!Ns::capable(Ns::current_user(), Ns::kCapSysChroot)) {
    return -DAVEOS_EPERM;
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, static_cast<uintptr_t>(a0), sizeof(path))) {
    return -DAVEOS_EFAULT;
  }
  return kstatus_to_errno(Process::current->fds.chroot(path));
}

int64_t sys_utimensat(TrapFrame* tf, int64_t a0, int64_t a1, int64_t a2,
                      int64_t a3) {
  constexpr int kAT_SYMLINK_NOFOLLOW = 0x100;
  constexpr int64_t kUtimeNow = 0x3fffffff;
  constexpr int64_t kUtimeOmit = 0x3ffffffe;
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  int flags = static_cast<int>(a3);
  if ((flags & ~kAT_SYMLINK_NOFOLLOW) != 0) {
    return -DAVEOS_EINVAL;
  }
  struct {
    int64_t tv_sec;
    int64_t tv_nsec;
  } ts[2]{};
  bool set_atime = true;
  bool set_mtime = true;
  int64_t atime_ns = static_cast<int64_t>(timer.realtime_ns());
  int64_t mtime_ns = atime_ns;
  if (a2 != 0) {
    if (!UAccess::copyin(ts, static_cast<uintptr_t>(a2), sizeof(ts))) {
      return -DAVEOS_EFAULT;
    }
    if (ts[0].tv_nsec == kUtimeOmit) {
      set_atime = false;
    } else if (ts[0].tv_nsec != kUtimeNow) {
      if (ts[0].tv_nsec < 0 || ts[0].tv_nsec >= 1000000000LL) {
        return -DAVEOS_EINVAL;
      }
      atime_ns = ts[0].tv_sec * 1000000000LL + ts[0].tv_nsec;
    }
    if (ts[1].tv_nsec == kUtimeOmit) {
      set_mtime = false;
    } else if (ts[1].tv_nsec != kUtimeNow) {
      if (ts[1].tv_nsec < 0 || ts[1].tv_nsec >= 1000000000LL) {
        return -DAVEOS_EINVAL;
      }
      mtime_ns = ts[1].tv_sec * 1000000000LL + ts[1].tv_nsec;
    }
  }
  int dirfd = static_cast<int>(a0);
  if (a1 == 0) {
    return kstatus_to_errno(Process::current->fds.futimens(
        dirfd, atime_ns, mtime_ns, set_atime, set_mtime));
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, static_cast<uintptr_t>(a1), sizeof(path))) {
    return -DAVEOS_EFAULT;
  }
  auto base = path_base(dirfd, path);
  if (!base) {
    return kerror_to_errno(base.error());
  }
  return kstatus_to_errno(Process::current->fds.utimens(
      path, *base, (flags & kAT_SYMLINK_NOFOLLOW) == 0, atime_ns, mtime_ns,
      set_atime, set_mtime));
}

int64_t sys_netif_list(int64_t a1, int64_t a2) {
  static_assert(sizeof(DaveOsIfList) == 56, "iflist matches libc");
  int max = static_cast<int>(a2);
  if (max < 0 || max > 32) {
    return -DAVEOS_EINVAL;
  }
  DaveOsIfList info[32];
  int n = 0;
  size_t const count = NetRegistry::count();
  for (size_t i = 0; i < count; i++) {
    NetDevice* dev = NetRegistry::at(i);
    if (dev == nullptr || dev->name() == nullptr || dev->name()[0] == '\0') {
      continue;
    }
    if (n >= max) {
      n++;
      continue;
    }
    DaveOsIfList& row = info[n];
    row = {};
    size_t k = 0;
    for (; k < sizeof(row.name) - 1 && dev->name()[k] != '\0'; k++) {
      row.name[k] = dev->name()[k];
    }
    row.name[k] = '\0';
    row.index = static_cast<int32_t>(i) + 1;
    Ipv4::IfConfig v4{};
    if (auto st = Ipv4::get_ifconfig(row.name, v4); st) {
      row.addr = v4.addr;
      row.netmask = v4.netmask;
    }
    Ipv6::IfConfig v6{};
    if (auto st = Ipv6::get_ifconfig(row.name, v6); st && v6.configured) {
      std::memcpy(row.addr6, v6.addr, 16);
      row.prefix6 = v6.prefix_len;
      row.v6_on = 1;
    }
    row.flags = netif_iff_flags(row.name, v4.configured, row.v6_on != 0);
    n++;
  }
  int const stored = n < max ? n : max;
  if (stored > 0 &&
      !UAccess::copyout(static_cast<uintptr_t>(a1), info,
                        static_cast<size_t>(stored) * sizeof(info[0]))) {
    return -DAVEOS_EFAULT;
  }
  return n;
}

/* Returns 0 with |tf| rewritten for the new image, or a negative errno. */
int64_t sys_execve(TrapFrame* tf, bool at, int64_t a0, int64_t a1, int64_t a2,
                   int64_t a3, int64_t a4) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return -DAVEOS_EINVAL;
  }
  const int flags = at ? static_cast<int>(a4) : 0;
  if (at && (flags & ~kAtEmptyPath) != 0) {
    return -DAVEOS_EINVAL;
  }
  char path[VFS_NAME_MAX];
  uintptr_t path_addr = static_cast<uintptr_t>(at ? a1 : a0);
  if (!UAccess::copyinstr(path, path_addr, sizeof(path))) {
    return -DAVEOS_EFAULT;
  }
  Vnode* image = nullptr;
  Vnode* first_dir = nullptr;
  // Both format_path and exec can sleep before exec takes a vnode reference.
  // Keep the original descriptor's file even if another thread reuses its fd.
  KRefPtr<File> at_file;
  const char* use_path = path;
  char label[VFS_NAME_MAX];
  if (at && (flags & kAtEmptyPath) != 0 && path[0] == '\0') {
    at_file = Process::current->fds.file_ref(static_cast<int>(a0));
    Vnode* vn = at_file ? at_file->path_node() : nullptr;
    if (vn == nullptr || vn->kind() != VnodeKind::Reg) {
      return -DAVEOS_EINVAL;
    }
    image = vn;
    if (vn->is_memfd()) {
      snprintf(label, sizeof(label), "memfd:%.*s",
               static_cast<int>(vn->name().size()), vn->name().data());
      use_path = label;
    } else if (vn->is_secret()) {
      snprintf(label, sizeof(label), "anon_inode:[secretmem]");
      use_path = label;
    } else if (vfs.format_path(vn, label, sizeof(label))) {
      use_path = label;
    } else {
      snprintf(label, sizeof(label), "anon");
      use_path = label;
    }
  } else if (path[0] == '\0') {
    return -DAVEOS_ENOENT;
  } else if (at && path[0] != '/' &&
             static_cast<int>(a0) != DAVEOS_AT_FDCWD) {
    at_file = Process::current->fds.file_ref(static_cast<int>(a0));
    Vnode* dir = at_file ? at_file->path_node() : nullptr;
    if (dir == nullptr || dir->kind() != VnodeKind::Dir) {
      return -DAVEOS_EINVAL;
    }
    first_dir = dir;
  }
  auto st = Process::current->exec(use_path, static_cast<uintptr_t>(at ? a2 : a1),
                                   static_cast<uintptr_t>(at ? a3 : a2), *tf,
                                   image, first_dir);
  return kstatus_to_errno(st);
}

uint64_t syscall_dispatch(TrapFrame* tf) {
  /* A parentless zombie from an earlier exit; this caller is not its thread. */
  Process::reap_orphan_zombies();
  const uint64_t orig_x0 = tf->x[0];
  bool mem_rerun = false; /* second try after an out-of-memory failure */
  /*
   * Publish the live trap frame before any IoBlock path so wakers'
   * set_result(thread, …) and ptrace regset inspection see this SVC's state.
   */
  if (scheduler.current != nullptr) {
    scheduler.current->sp = tf;
    if (trap_from_el0(tf)) {
      scheduler.current->user_tf = tf;
    }
  }
  struct UserTfScope {
    Thread* t;
    ~UserTfScope() {
      if (t != nullptr) {
        t->user_tf = nullptr;
      }
    }
  } user_tf_scope{trap_from_el0(tf) ? static_cast<Thread*>(scheduler.current)
                                  : nullptr};

  uint64_t number = tf->x[8];
  if (kSafetyBuild && trap_from_el0(tf) && Process::current != nullptr &&
      !syscall_allowed(&Process::current->syscall_allow, number)) {
    tf->x[0] = static_cast<uint64_t>(-DAVEOS_EPERM);
    return reinterpret_cast<uint64_t>(tf);
  }
  struct SysProfScope {
    Thread* t;
    explicit SysProfScope(uint64_t n) : t(scheduler.current) {
      KProf::syscall_begin(t, n);
    }
    ~SysProfScope() { KProf::syscall_end(t); }
  } sys_prof(number);
  int64_t a0 = static_cast<int64_t>(tf->x[0]);
  int64_t a1 = static_cast<int64_t>(tf->x[1]);
  int64_t a2 = static_cast<int64_t>(tf->x[2]);
  int64_t a3 = static_cast<int64_t>(tf->x[3]);
  int64_t a4 = static_cast<int64_t>(tf->x[4]);
  int64_t a5 = static_cast<int64_t>(tf->x[5]);
  int64_t result = 0;

  bool trace_exit = false;
  if (trap_from_el0(tf)) {
    if (UThread::exit_if_requested()) {
      return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
    }
    scheduler.current->mem_short = 0;
    scheduler.current->mem_no_retry = 0;
    mem_rerun = scheduler.current->mem_retried != 0;
    scheduler.current->mem_retried = 0;
    trace_exit = Ptrace::syscall_enter();
    if (Process::current == nullptr || Process::current->state != PROC_LIVE) {
      return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
    }
    /* The tracer may have rewritten the registers at the entry stop. */
    number = tf->x[8];
    a0 = static_cast<int64_t>(tf->x[0]);
    a1 = static_cast<int64_t>(tf->x[1]);
    a2 = static_cast<int64_t>(tf->x[2]);
    a3 = static_cast<int64_t>(tf->x[3]);
    a4 = static_cast<int64_t>(tf->x[4]);
    a5 = static_cast<int64_t>(tf->x[5]);
  }

  bool filtered = false;
#if DAVEOS_CONFIG_BPF
  if (trap_from_el0(tf) && scheduler.current->seccomp) {
    const auto decision = Seccomp::evaluate(*tf, result);
    if (decision == Seccomp::Decision::Terminated) {
      return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
    }
    filtered = decision == Seccomp::Decision::Return;
  }
#endif
  // A restricted thread cannot change the mount topology, import arbitrary
  // task descriptors, trace other tasks or replace kernel code.
  if (filtered) {
    // A denied syscall still takes the normal ptrace and signal return path.
  } else if (Landlock::active() &&
      (number == __NR_mount || number == __NR_umount2 ||
       number == __NR_init_module || number == __NR_delete_module ||
       number == __NR_ptrace || number == __NR_pidfd_getfd ||
       number == DAVEOS_SYS_PIDFD_GETFDS)) {
    result = -DAVEOS_EPERM;
  } else switch (number) {
    case __NR_seccomp:
#if DAVEOS_CONFIG_BPF
      result = trap_from_el0(tf) && Process::current
                   ? Seccomp::control(a0, a1, a2) : -DAVEOS_EINVAL;
#else
      result = -DAVEOS_ENOSYS;
#endif
      break;
    case __NR_landlock_create_ruleset:
    case __NR_landlock_add_rule:
    case __NR_landlock_restrict_self:
      if (!trap_from_el0(tf) || !Process::current || !scheduler.current) {
        result = -DAVEOS_EINVAL;
      } else if (number == __NR_landlock_create_ruleset) {
        result = Landlock::create(a0, a1, a2);
      } else if (number == __NR_landlock_add_rule) {
        result = Landlock::add_rule(a0, a1, a2, a3);
      } else {
        result = Landlock::restrict_self(a0, a1);
      }
      break;
    case __NR_write: {
      NonblockIoScope nb_io(static_cast<int>(a0));
      SockTimeoutScope to_io(static_cast<int>(a0), false);
      result = finish_write_io(
          [&] {
            return sys_write(tf, a0, static_cast<uintptr_t>(a1),
                             static_cast<uint64_t>(a2));
          },
          static_cast<int>(a0));
      break;
    }

    case __NR_read: {
      NonblockIoScope nb_io(static_cast<int>(a0));
      SockTimeoutScope to_io(static_cast<int>(a0), true);
      /* Parked readers (eventfd/timerfd/inotify/signalfd) are completed
       * with kRetryWait by producers; re-run the read so the copy happens
       * in the reader's own context. */
      do {
        auto r = sys_read(tf, a0, static_cast<uintptr_t>(a1),
                          static_cast<uint64_t>(a2));
        result = kis_block(r) ? thread_wait_io()
                              : io_errno(r, static_cast<int>(a0));
      } while (result == Ptrace::kRetryWait);
      break;
    }

    case __NR_readv: {
      NonblockIoScope nb_io(static_cast<int>(a0));
      SockTimeoutScope to_io(static_cast<int>(a0), true);
      do {
        auto r = sys_readv(tf, a0, static_cast<uintptr_t>(a1),
                           static_cast<int>(a2));
        result = kis_block(r) ? thread_wait_io()
                              : io_errno(r, static_cast<int>(a0));
      } while (result == Ptrace::kRetryWait);
      break;
    }

    case __NR_writev: {
      NonblockIoScope nb_io(static_cast<int>(a0));
      SockTimeoutScope to_io(static_cast<int>(a0), false);
      result = finish_write_io(
          [&] {
            return sys_writev(tf, a0, static_cast<uintptr_t>(a1),
                              static_cast<int>(a2));
          },
          static_cast<int>(a0));
      break;
    }

    case __NR_lseek: {
      auto r = sys_lseek(tf, a0, static_cast<int64_t>(a1),
                         static_cast<int>(a2));
      /* A pipe or device is not seekable. Other Inval stays EINVAL. */
      if (!r && r.error() == KError::Inval && Process::current != nullptr) {
        File* f = Process::current->fds.file(static_cast<int>(a0));
        if (f != nullptr && !f->seekable()) {
          result = -DAVEOS_ESPIPE;
          break;
        }
      }
      result = kresult_to_errno(r);
      break;
    }

    case __NR_pread64:
      result = sys_positioned(tf, a0, static_cast<uintptr_t>(a1),
                              static_cast<uint64_t>(a2), a3, false);
      break;

    case __NR_pwrite64:
      result = sys_positioned(tf, a0, static_cast<uintptr_t>(a1),
                              static_cast<uint64_t>(a2), a3, true);
      break;

    case __NR_preadv: {
      NonblockIoScope nb_io(static_cast<int>(a0));
      auto r = sys_preadv(tf, a0, static_cast<uintptr_t>(a1),
                          static_cast<int>(a2), static_cast<int64_t>(a3),
                          false);
      result = kis_block(r) ? thread_wait_io()
                            : io_errno(r, static_cast<int>(a0));
      break;
    }

    case __NR_pwritev: {
      NonblockIoScope nb_io(static_cast<int>(a0));
      auto r = sys_preadv(tf, a0, static_cast<uintptr_t>(a1),
                          static_cast<int>(a2), static_cast<int64_t>(a3), true);
      result = kis_block(r) ? thread_wait_io()
                            : io_errno(r, static_cast<int>(a0));
      break;
    }

    case __NR_openat:
      result = open_errno(sys_openat(
          tf, static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<int>(a2), static_cast<int>(a3)));
      break;

    case __NR_close:
      result = kstatus_to_errno(sys_close(tf, a0));
      break;

    case __NR_getdents64:
      result = kresult_to_errno(
          sys_getdents64(tf, a0, static_cast<uintptr_t>(a1),
                         static_cast<size_t>(a2)));
      break;

    case __NR_ftruncate:
      result = kstatus_to_errno(sys_ftruncate(tf, a0, static_cast<int64_t>(a1)));
      break;

    case __NR_memfd_create:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kresult_to_errno(memfd_sys_create(static_cast<uintptr_t>(a0),
                                                static_cast<unsigned>(a1)));
      break;

    case __NR_memfd_secret:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kresult_to_errno(memfd_sys_secret(static_cast<unsigned>(a0)));
      break;

    case __NR_truncate:
      result = kstatus_to_errno(
          sys_truncate(tf, static_cast<uintptr_t>(a0), static_cast<int64_t>(a1)));
      break;

    case __NR_sync:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(vfs.sync());
      break;

    case __NR_syncfs:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(vfs.sync());
      break;

    case __NR_setreuid:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::setresuid(
          static_cast<uint32_t>(a0), static_cast<uint32_t>(a1),
          static_cast<uint32_t>(-1)));
      break;

    case __NR_setregid:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::setresgid(
          static_cast<uint32_t>(a0), static_cast<uint32_t>(a1),
          static_cast<uint32_t>(-1)));
      break;

    case __NR_personality:
      /* Report the current persona; DaveOS user processes are Linux-shaped. */
      result = 0;
      break;

    case __NR_fsync:
    case __NR_fdatasync:
      result = kstatus_to_errno(sys_fsync(tf, a0));
      break;

    case __NR_fallocate:
      result = kstatus_to_errno(sys_fallocate(tf, a0, static_cast<int>(a1),
                                             static_cast<int64_t>(a2),
                                             static_cast<int64_t>(a3)));
      break;

    case __NR_fadvise64:
      result = kstatus_to_errno(sys_fadvise(tf, a0, static_cast<int64_t>(a1),
                                           static_cast<int64_t>(a2),
                                           static_cast<int>(a3)));
      if (result == -DAVEOS_EINVAL && Process::current != nullptr) {
        File* f = Process::current->fds.file(static_cast<int>(a0));
        if (f != nullptr && !f->seekable() && a3 >= 0 && a3 <= 5 && a1 >= 0 &&
            a2 >= 0) {
          result = -DAVEOS_ESPIPE;
        }
      }
      break;

    case DAVEOS_SYS_SHM_OPEN:
      result = kresult_to_errno(
          sys_shm_open(tf, static_cast<uintptr_t>(a0), static_cast<int>(a1),
                       static_cast<int>(a2)));
      break;

    case DAVEOS_SYS_SHM_UNLINK:
      result = kstatus_to_errno(
          sys_shm_unlink(tf, static_cast<uintptr_t>(a0)));
      break;

    case __NR_mkdirat:
      result = kstatus_to_errno(sys_mkdir(tf, static_cast<int>(a0),
                                          static_cast<uintptr_t>(a1),
                                          static_cast<uint32_t>(a2)));
      break;

    case __NR_mknodat:
      result = sys_mknodat(tf, static_cast<int>(a0),
                           static_cast<uintptr_t>(a1),
                           static_cast<uint32_t>(a2),
                           static_cast<uint32_t>(a3));
      break;

    case __NR_umask:
      result = Process::set_umask(static_cast<uint32_t>(a0));
      break;

    case __NR_unlinkat:
      result = kstatus_to_errno(sys_unlink(tf, static_cast<int>(a0),
                                           static_cast<uintptr_t>(a1),
                                           static_cast<int>(a2)));
      break;

    case __NR_chdir:
      result = kstatus_to_errno(sys_chdir(tf, static_cast<uintptr_t>(a0)));
      break;

    case __NR_getcwd:
      result = kstatus_to_errno(
          sys_getcwd(tf, static_cast<uintptr_t>(a0), static_cast<uint64_t>(a1)));
      break;

    case DAVEOS_SYS_FS_CANONICAL:
      result = kstatus_to_errno(sys_realpath(
          tf, static_cast<uintptr_t>(a0), static_cast<uintptr_t>(a1),
          static_cast<uint64_t>(a2)));
      break;

    case DAVEOS_SYS_FS_OPEN_DIRECTORY:
      result = kresult_to_errno(sys_opendir(tf, static_cast<uintptr_t>(a0)));
      break;

    case DAVEOS_SYS_FS_READ_DIRECTORY:
      result = kresult_to_errno(
          sys_readdir(tf, a0, static_cast<uintptr_t>(a1)));
      break;

    case DAVEOS_SYS_FS_CLOSE_DIRECTORY:
      result = kstatus_to_errno(sys_closedir(tf, a0));
      break;

    case __NR_renameat:
      result = kstatus_to_errno(
          sys_rename(tf, static_cast<int>(a0), static_cast<uintptr_t>(a1),
                     static_cast<int>(a2), static_cast<uintptr_t>(a3)));
      break;

    case __NR_renameat2:
      result = kstatus_to_errno(sys_renameat2(
          tf, static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<int>(a2), static_cast<uintptr_t>(a3),
          static_cast<int>(a4)));
      break;

    case DAVEOS_SYS_FS_STATUS:
      result = kstatus_to_errno(
          sys_fs_status(tf, static_cast<uintptr_t>(a0), static_cast<int>(a1),
                        static_cast<uintptr_t>(a2)));
      break;

    case DAVEOS_SYS_FS_DESCRIPTOR_STATUS:
      result = kstatus_to_errno(
          sys_fs_descriptor_status(tf, a0, static_cast<uintptr_t>(a1)));
      break;

    case __NR_symlinkat:
      result = kstatus_to_errno(
          sys_symlink(tf, static_cast<uintptr_t>(a0), static_cast<int>(a1),
                      static_cast<uintptr_t>(a2)));
      break;

    case __NR_readlinkat:
      result = kresult_to_errno(
          sys_readlink(tf, static_cast<int>(a0), static_cast<uintptr_t>(a1),
                       static_cast<uintptr_t>(a2), static_cast<uint64_t>(a3)));
      break;

    case __NR_linkat:
      result = kstatus_to_errno(
          sys_hardlink(tf, static_cast<int>(a0), static_cast<uintptr_t>(a1),
                       static_cast<int>(a2), static_cast<uintptr_t>(a3)));
      (void)a4; /* flags ignored */
      break;

    case __NR_fchmodat:
      result = kstatus_to_errno(
          sys_chmod(tf, static_cast<int>(a0), static_cast<uintptr_t>(a1),
                    static_cast<uint32_t>(a2),
                    /* follow unless AT_SYMLINK_NOFOLLOW */ (a3 & 0x100) == 0));
      break;

    case DAVEOS_SYS_FS_SET_MODIFICATION_TIME:
      result = kstatus_to_errno(
          sys_set_mtime(tf, static_cast<uintptr_t>(a0),
                        static_cast<uintptr_t>(a1)));
      break;

    case __NR_pipe2:
      /* Only O_NONBLOCK and O_CLOEXEC are defined here. */
      if ((a1 & ~static_cast<uint64_t>(VFS_O_NONBLOCK | 02000000)) != 0) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(sys_pipe(tf, static_cast<uintptr_t>(a0),
                                         static_cast<int>(a1)));
      break;

    case DAVEOS_SYS_PIPE_BUF:
      result = kresult_to_errno(sys_pipe_buf(tf, static_cast<int>(a0),
                                             static_cast<size_t>(a1),
                                             static_cast<uintptr_t>(a2)));
      break;

    case DAVEOS_SYS_PIPE_CHAN:
      result = kresult_to_errno(sys_pipe_chan(static_cast<int>(a0),
                                              static_cast<uintptr_t>(a1),
                                              static_cast<size_t>(a2)));
      break;

    case DAVEOS_SYS_PIPE_GEOMETRY:
      result = kresult_to_errno(sys_pipe_geometry(static_cast<int>(a0),
                                                  static_cast<uintptr_t>(a1),
                                                  static_cast<int>(a2)));
      break;

#if DAVEOS_CONFIG_SERVICES
    case DAVEOS_SYS_SERVICE_BIND:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kresult_to_errno(service_bind(static_cast<uint32_t>(a0),
                                             static_cast<uint32_t>(a1)));
      break;
#endif

    case DAVEOS_SYS_PMEM_CREATE:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kresult_to_errno(
          Process::current->fds.pmem_create(static_cast<size_t>(a0),
                                            static_cast<uint32_t>(a1)));
      break;

    case DAVEOS_SYS_PMEM_INFO:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(
          Process::current->fds.pmem_info(static_cast<int>(a0),
                                          static_cast<uintptr_t>(a1)));
      break;

    case DAVEOS_SYS_PMEM_SYNC:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(
          Process::current->fds.pmem_sync(static_cast<int>(a0),
                                          static_cast<int>(a1),
                                          static_cast<size_t>(a2),
                                          static_cast<size_t>(a3)));
      break;

    case DAVEOS_SYS_WLAN_JOIN:
      result = sys_wlan_join(tf, static_cast<uintptr_t>(a0),
                             static_cast<uintptr_t>(a1));
      break;

    case DAVEOS_SYS_PIPE_READER:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kresult_to_errno(
          Process::current->fds.pipe_reader(static_cast<int>(a0)));
      break;

    case DAVEOS_SYS_PIPE_MSG: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      NonblockIoScope nb_io(static_cast<int>(a0));
      auto r = Process::current->fds.pipe_msg(static_cast<int>(a0),
                                              static_cast<uintptr_t>(a1));
      result = kis_block(r) ? thread_wait_io()
                            : io_errno(r, static_cast<int>(a0));
      break;
    }

    case __NR_dup:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kresult_to_errno(Process::current->fds.dup(static_cast<int>(a0)));
      break;

    case __NR_dup3:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kresult_to_errno(Process::current->fds.dup3(
          static_cast<int>(a0), static_cast<int>(a1), static_cast<int>(a2)));
      break;

    case __NR_fcntl:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      /* F_GETLK/SETLK/SETLKW (5–7) and F_OFD_GETLK/SETLK/SETLKW (36–38). */
      if (a1 == 5 || a1 == 6 || a1 == 7 || a1 == 36 || a1 == 37 || a1 == 38) {
        KRefPtr<File> locked =
            Process::current->fds.file_ref(static_cast<int>(a0));
        result = FileLock::fcntl(locked.get(), static_cast<int>(a1),
                                 static_cast<uintptr_t>(a2));
        break;
      }
      if (a1 == 1031 || a1 == 1032) {
        File* pf = Process::current->fds.file(static_cast<int>(a0));
        if (pf == nullptr) {
          result = -DAVEOS_EBADF;
          break;
        }
        Pipe* pipe = pf->pipe();
        if (pipe == nullptr) {
          result = -DAVEOS_EINVAL;
          break;
        }
        result = pipe->fcntl_size(static_cast<int>(a1), a2);
        break;
      }
      result = kresult_to_errno(Process::current->fds.fcntl(
          static_cast<int>(a0), static_cast<int>(a1), static_cast<int>(a2)));
      break;

    case __NR_flock:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      {
        KRefPtr<File> fl = Process::current->fds.file_ref(static_cast<int>(a0));
        result = FileLock::flock(fl.get(), static_cast<int>(a1));
      }
      break;

    case __NR_socket:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kresult_to_errno(Process::current->fds.socket(
          static_cast<int>(a0), static_cast<int>(a1), static_cast<int>(a2)));
      break;

    case __NR_socketpair:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kresult_to_errno(Process::current->fds.socketpair(
          static_cast<int>(a0), static_cast<int>(a1), static_cast<int>(a2),
          static_cast<uintptr_t>(a3)));
      break;

    case __NR_bind:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::current->fds.bind(
          static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<uint32_t>(a2)));
      break;

    case __NR_listen:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(
          Process::current->fds.listen(static_cast<int>(a0),
                                       static_cast<int>(a1)));
      break;

    case __NR_accept: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      NonblockIoScope nb_io(static_cast<int>(a0));
      SockTimeoutScope to_io(static_cast<int>(a0), true);
      auto r = Process::current->fds.accept(static_cast<int>(a0),
                                            static_cast<uintptr_t>(a1),
                                            static_cast<uintptr_t>(a2));
      result = kis_block(r) ? thread_wait_io()
                            : io_errno(r, static_cast<int>(a0));
      break;
    }

    case __NR_accept4: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      NonblockIoScope nb_io(static_cast<int>(a0));
      SockTimeoutScope to_io(static_cast<int>(a0), true);
      auto r = Process::current->fds.accept4(
          static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<uintptr_t>(a2), static_cast<int>(a3));
      result = kis_block(r) ? thread_wait_io()
                            : io_errno(r, static_cast<int>(a0));
      break;
    }

    case __NR_connect: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      NonblockIoScope nb_io(static_cast<int>(a0));
      SockTimeoutScope to_io(static_cast<int>(a0), false);
      auto st = Process::current->fds.connect(static_cast<int>(a0),
                                              static_cast<uintptr_t>(a1),
                                              static_cast<uint32_t>(a2));
      if (kis_block(st)) {
        result = thread_wait_io();
      } else if (!st && st.error() == KError::Again) {
        /* A full Unix backlog queued nothing: the caller must retry. */
        File* f = Process::current->fds.file(static_cast<int>(a0));
        result = f && f->unix_sock() ? -DAVEOS_EAGAIN : -DAVEOS_EINPROGRESS;
      } else {
        result = kstatus_to_errno(st);
      }
      break;
    }

    case __NR_sendto: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      const bool nb = (static_cast<int>(a3) & kMsgDontwait) != 0;
      NonblockIoScope nb_io(static_cast<int>(a0), nb);
      SockTimeoutScope to_io(static_cast<int>(a0), false);
      result = finish_write_io(
          [&] {
            return Process::current->fds.send(static_cast<int>(a0),
                                              static_cast<uintptr_t>(a1),
                                              static_cast<size_t>(a2),
                                              static_cast<int>(a3));
          },
          static_cast<int>(a0), nb);
      break;
    }

    case __NR_recvfrom: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      const bool nb = (static_cast<int>(a3) & kMsgDontwait) != 0;
      NonblockIoScope nb_io(static_cast<int>(a0), nb);
      SockTimeoutScope to_io(static_cast<int>(a0), true);
      auto r = Process::current->fds.recv(static_cast<int>(a0),
                                          static_cast<uintptr_t>(a1),
                                          static_cast<size_t>(a2),
                                          static_cast<int>(a3));
      result = kis_block(r) ? thread_wait_io()
                            : io_errno(r, static_cast<int>(a0), nb);
      break;
    }

    case __NR_sendmsg: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      const bool nb = (static_cast<int>(a2) & kMsgDontwait) != 0;
      NonblockIoScope nb_io(static_cast<int>(a0), nb);
      SockTimeoutScope to_io(static_cast<int>(a0), false);
      result = finish_write_io(
          [&] {
            return Process::current->fds.sendmsg(static_cast<int>(a0),
                                                 static_cast<uintptr_t>(a1),
                                                 static_cast<int>(a2));
          },
          static_cast<int>(a0), nb);
      break;
    }

    case __NR_recvmsg: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      const bool nb = (static_cast<int>(a2) & kMsgDontwait) != 0;
      NonblockIoScope nb_io(static_cast<int>(a0), nb);
      SockTimeoutScope to_io(static_cast<int>(a0), true);
      auto r = Process::current->fds.recvmsg(static_cast<int>(a0),
                                             static_cast<uintptr_t>(a1),
                                             static_cast<int>(a2));
      result = kis_block(r) ? thread_wait_io()
                            : io_errno(r, static_cast<int>(a0), nb);
      break;
    }

    case __NR_shutdown:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(
          Process::current->fds.shutdown(static_cast<int>(a0),
                                         static_cast<int>(a1)));
      break;

    case __NR_setsockopt:
      result = kstatus_to_errno(sys_setsockopt(
          tf, static_cast<int>(a0), static_cast<int>(a1), static_cast<int>(a2),
          static_cast<uintptr_t>(a3), static_cast<uint32_t>(a4)));
      break;

    case __NR_getsockopt:
      result = kstatus_to_errno(sys_getsockopt(
          tf, static_cast<int>(a0), static_cast<int>(a1), static_cast<int>(a2),
          static_cast<uintptr_t>(a3), static_cast<uintptr_t>(a4)));
      break;

    case __NR_getsockname:
      result = kstatus_to_errno(sys_getsockname(
          tf, static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<uintptr_t>(a2)));
      break;

    case __NR_getpeername:
      result = kstatus_to_errno(sys_getpeername(
          tf, static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<uintptr_t>(a2)));
      break;

    case DAVEOS_SYS_HEAP_LOCK:
      trap_set_irq_masked(tf, true);
      result = 0;
      break;

    case DAVEOS_SYS_HEAP_UNLOCK:
      trap_set_irq_masked(tf, false);
      result = 0;
      break;

    case __NR_sched_yield: {
      /* Commit return value before delivery so a SigFrame saves x0==0. */
      tf->x[0] = 0;
      if (trace_exit) {
        Ptrace::syscall_exit();
      }
      if (trap_from_el0(tf)) {
        SigDeliver d = Process::deliver_signals(tf);
        if (d == SigDeliver::Exited || d == SigDeliver::Stopped) {
          return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
        }
        if (d == SigDeliver::Handled) {
          return reinterpret_cast<uint64_t>(tf);
        }
      }
      return scheduler.yield_switch(reinterpret_cast<uint64_t>(tf));
    }

    case __NR_nanosleep:
    case DAVEOS_SYS_THREAD_SLEEP: {
      struct timespec req{};
      if (a0 == 0) {
        result = -DAVEOS_EFAULT;
        break;
      }
      if (!trap_from_el0(tf)) {
        req = *reinterpret_cast<const struct timespec*>(
            static_cast<uintptr_t>(a0));
      } else if (!UAccess::copyin(&req, static_cast<uintptr_t>(a0),
                                  sizeof(req))) {
        result = -DAVEOS_EFAULT;
        break;
      }
      if (req.tv_sec < 0 || req.tv_nsec < 0 || req.tv_nsec >= 1000000000L) {
        result = -DAVEOS_EINVAL;
        break;
      }
      uint32_t ticks = timespec_to_ticks(&req);
      result = sys_sleep_for_ticks(tf, ticks, static_cast<uintptr_t>(a1), true);
      break;
    }

    case __NR_clock_nanosleep: {
      if (!trap_from_el0(tf) || a2 == 0) {
        result = a2 == 0 ? -DAVEOS_EFAULT : -DAVEOS_EINVAL;
        break;
      }
      int const clockid = static_cast<int>(a0);
      int const flags = static_cast<int>(a1);
      if ((clockid != 0 && clockid != 1) ||
          (flags != 0 && flags != 1)) {
        result = -DAVEOS_EINVAL;
        break;
      }
      struct timespec req{};
      if (!UAccess::copyin(&req, static_cast<uintptr_t>(a2), sizeof(req))) {
        result = -DAVEOS_EFAULT;
        break;
      }
      if (req.tv_sec < 0 || req.tv_nsec < 0 || req.tv_nsec >= 1000000000L) {
        result = -DAVEOS_EINVAL;
        break;
      }
      uint32_t ticks = 0;
      if ((flags & 1) != 0) {
        uint64_t now = clockid == 0 ? timer.realtime_ns() : timer.monotonic_ns();
        uint64_t target = static_cast<uint64_t>(req.tv_sec) * 1000000000ull +
                          static_cast<uint64_t>(req.tv_nsec);
        if (target > now) {
          uint64_t delta = target - now;
          struct timespec rel{};
          rel.tv_sec = static_cast<time_t>(delta / 1000000000ull);
          rel.tv_nsec = static_cast<long>(delta % 1000000000ull);
          ticks = timespec_to_ticks(&rel);
        }
      } else {
        ticks = timespec_to_ticks(&req);
      }
      result = sys_sleep_for_ticks(tf, ticks, static_cast<uintptr_t>(a3),
                                   (flags & 1) == 0);
      break;
    }

    case __NR_rt_sigsuspend: {
      if (!trap_from_el0(tf) || Process::current == nullptr ||
          scheduler.current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      uint64_t mask = 0;
      if (!UAccess::copyin(&mask, static_cast<uintptr_t>(a0), sizeof(mask))) {
        result = -DAVEOS_EFAULT;
        break;
      }
      Process::current->begin_sigsuspend(mask);
      result = -DAVEOS_EINTR;
      for (;;) {
        if (Process::has_actionable_signal()) {
          scheduler.unpark_current();
          break;
        }
        bool park_now = false;
        {
          IrqSave lock;
          if (!Process::has_actionable_signal()) {
            scheduler.sleep_current(100000);
            park_now = true;
          }
        }
        if (park_now) {
          thread_block();
        }
      }
      if (scheduler.current != nullptr) {
        IrqSave lock;
        scheduler.current->sp = tf;
      }
      break;
    }

    case __NR_rt_sigpending: {
      if (!trap_from_el0(tf) || Process::current == nullptr ||
          scheduler.current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      uint64_t pend = (Process::current->sig_pending |
                       scheduler.current->sig_pending) &
                      scheduler.current->sig_mask;
      if (!UAccess::copyout(static_cast<uintptr_t>(a0), &pend, sizeof(pend))) {
        result = -DAVEOS_EFAULT;
        break;
      }
      result = 0;
      break;
    }

    case __NR_rt_sigtimedwait: {
      if (!trap_from_el0(tf) || Process::current == nullptr ||
          scheduler.current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      uint64_t watch = 0;
      if (!UAccess::copyin(&watch, static_cast<uintptr_t>(a0), sizeof(watch))) {
        result = -DAVEOS_EFAULT;
        break;
      }
      uint64_t deadline = UINT64_MAX;
      if (a2 != 0) {
        struct {
          int64_t tv_sec;
          int64_t tv_nsec;
        } ts{};
        if (!UAccess::copyin(&ts, static_cast<uintptr_t>(a2), sizeof(ts))) {
          result = -DAVEOS_EFAULT;
          break;
        }
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000) {
          result = -DAVEOS_EINVAL;
          break;
        }
        deadline = timer.monotonic_ns() +
                   static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
                   static_cast<uint64_t>(ts.tv_nsec);
      }
      int32_t value = 0;
      int sig = 0;
      /* Let signal delivery wake us while parked, even though |watch| is
       * blocked (that is the whole point of sigwait). */
      scheduler.current->sigwait_watch = watch;
      for (;;) {
        if (Process::current == nullptr) {
          result = -DAVEOS_EINVAL;
          break;
        }
        sig = Process::current->poll_sigwait(watch, &value);
        if (sig != 0) {
          scheduler.unpark_current();
          break;
        }
        uint64_t now = timer.monotonic_ns();
        if (now >= deadline) {
          scheduler.unpark_current();
          result = -DAVEOS_EAGAIN;
          break;
        }
        uint64_t left_ns = deadline == UINT64_MAX ? 100000000000ull
                                                   : deadline - now;
        uint32_t ticks = static_cast<uint32_t>(left_ns / 10000000ull);
        if (ticks == 0) {
          ticks = 1;
        }
        bool park_now = false;
        {
          IrqSave lock;
          if (Process::current == nullptr) {
            sig = 0;
            result = -DAVEOS_EINVAL;
            break;
          }
          sig = Process::current->poll_sigwait(watch, &value);
          if (sig == 0) {
            scheduler.sleep_current(ticks);
            park_now = true;
          }
        }
        if (park_now) {
          thread_block();
        }
        if (sig != 0) {
          scheduler.unpark_current();
          break;
        }
      }
      if (scheduler.current != nullptr) {
        IrqSave lock;
        scheduler.current->sigwait_watch = 0;
        scheduler.current->sp = tf;
      }
      if (sig == 0) {
        break;
      }
      if (a1 != 0) {
        DaveosSiginfo info{};
        info.si_signo = sig;
        info.si_code = value != 0 ? 2 : 0; /* SI_QUEUE or SI_USER */
        info.si_value = value;
        if (!UAccess::copyout(static_cast<uintptr_t>(a1), &info, sizeof(info))) {
          result = -DAVEOS_EFAULT;
          break;
        }
      }
      result = sig;
      break;
    }

    case __NR_rt_sigqueueinfo: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      DaveosSiginfo info{};
      if (a2 != 0 &&
          !UAccess::copyin(&info, static_cast<uintptr_t>(a2), sizeof(info))) {
        result = -DAVEOS_EFAULT;
        break;
      }
      result = kstatus_to_errno(Process::sigqueue(
          static_cast<uint32_t>(a0), static_cast<int>(a1),
          static_cast<int32_t>(info.si_value)));
      break;
    }

    case __NR_rt_tgsigqueueinfo: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      DaveosSiginfo info{};
      if (a3 != 0 &&
          !UAccess::copyin(&info, static_cast<uintptr_t>(a3), sizeof(info))) {
        result = -DAVEOS_EFAULT;
        break;
      }
      result = kstatus_to_errno(Process::tgsigqueue(
          static_cast<uint32_t>(a0), static_cast<uint32_t>(a1),
          static_cast<int>(a2), static_cast<int32_t>(info.si_value)));
      break;
    }

    case __NR_setitimer:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::setitimer(
          static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<uintptr_t>(a2)));
      break;

    case __NR_getitimer:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::getitimer(
          static_cast<int>(a0), static_cast<uintptr_t>(a1)));
      break;

    case __NR_timer_create:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::timer_create(
          static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<uintptr_t>(a2)));
      break;

    case __NR_timer_settime:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::timer_settime(
          static_cast<int>(a0), static_cast<int>(a1),
          static_cast<uintptr_t>(a2), static_cast<uintptr_t>(a3)));
      break;

    case __NR_timer_gettime:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::timer_gettime(
          static_cast<int>(a0), static_cast<uintptr_t>(a1)));
      break;

    case __NR_timer_delete:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::timer_delete(static_cast<int>(a0)));
      break;

    case __NR_timer_getoverrun:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::timer_getoverrun(static_cast<int>(a0));
      break;

    case DAVEOS_SYS_THREAD_KICK:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::thread_kick(static_cast<uint32_t>(a0));
      break;

    case DAVEOS_SYS_THREAD_GETATTR: {
      if (!trap_from_el0(tf) || Process::current == nullptr || a0 > UINT32_MAX) {
        result = -DAVEOS_EINVAL;
        break;
      }
      DaveOsThreadCreate info{};
      {
        IrqSave lock;
        Thread* t = Process::current->find_thread(static_cast<uint32_t>(a0));
        if (t == nullptr || (t->uflags & THREAD_UF_EXITED) != 0) {
          result = -DAVEOS_ESRCH;
          break;
        }
        if (t->stack_bytes == 0) {
          result = -DAVEOS_EINVAL;
          break;
        }
        info.stack_base = t->stack_low;
        info.stack_size = t->stack_bytes;
        info.guard_size = t->stack_guard;
        if ((t->uflags & THREAD_UF_DETACHED) != 0) {
          info.flags = DAVEOS_THREAD_DETACHED;
        }
      }
      result = UAccess::copyout(a1, &info, sizeof(info)) ? 0 : -DAVEOS_EFAULT;
      break;
    }

    case DAVEOS_SYS_THREAD_SELF:
      result = scheduler.current != nullptr && scheduler.current->tid != 0
                   ? static_cast<int64_t>(scheduler.current->tid)
                   : (scheduler.current != nullptr
                          ? static_cast<int64_t>(scheduler.current->id)
                          : 0);
      break;

    case DAVEOS_SYS_GET_TP:
      result = static_cast<int64_t>(cpu_get_user_tls());
      break;

    case DAVEOS_SYS_SET_TP: {
      /* Per-thread: the scheduler restores user_tls on every switch.
       * a1 = bytes of static TLS the loader laid out after the TCB (main
       * plus DSOs).  a2 = user address of that image (span bytes, laid out
       * from TP+16), or 0.  New threads get blocks at least span bytes and
       * start from the image. */
      Process* p = Process::current;
      if (!trap_from_el0(tf) || scheduler.current == nullptr || p == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      uint64_t span = static_cast<uint64_t>(a1);
      if (span > (uint64_t{1} << 20)) {
        result = -DAVEOS_EINVAL;
        break;
      }
      if (span > p->tls_memsz) {
        p->tls_memsz = static_cast<size_t>(span);
      }
      if (a2 != 0 && span == 0) {
        result = -DAVEOS_EINVAL;
        break;
      }
      p->tls_init_user = static_cast<uintptr_t>(a2);
      p->tls_init_len = a2 != 0 ? static_cast<size_t>(span) : 0;
      scheduler.current->user_tls = static_cast<uint64_t>(a0);
      cpu_set_user_tls(static_cast<uint64_t>(a0));
      result = 0;
      break;
    }

    case DAVEOS_SYS_THREAD_CREATE: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      auto r = Process::thread_create(static_cast<uintptr_t>(a0),
                                      static_cast<uintptr_t>(a1),
                                      static_cast<uintptr_t>(a2),
                                      static_cast<uintptr_t>(a3),
                                      static_cast<uintptr_t>(a4));
      if (!r) {
        if (r.error() == KError::Nomem) {
          result = -DAVEOS_ENOMEM;
        } else if (r.error() == KError::Fault) {
          result = -DAVEOS_EFAULT;
        } else if (r.error() == KError::Again) {
          result = -DAVEOS_EAGAIN;
        } else {
          result = -DAVEOS_EINVAL;
        }
      } else {
        result = *r;
      }
      break;
    }

    case DAVEOS_SYS_THREAD_JOIN: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      auto st = Process::thread_join(static_cast<uint32_t>(a0),
                                     static_cast<uintptr_t>(a1));
      if (kis_block(st)) {
        result = thread_wait_io();
        break;
      }
      if (!st) {
        result = st.error() == KError::NotFound ? -DAVEOS_ESRCH : -DAVEOS_EINVAL;
      } else {
        result = 0;
      }
      break;
    }

    case DAVEOS_SYS_THREAD_DETACH: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      auto st = Process::thread_detach(static_cast<uint32_t>(a0));
      if (!st) {
        result = st.error() == KError::NotFound ? -DAVEOS_ESRCH : -DAVEOS_EINVAL;
      } else {
        result = 0;
      }
      break;
    }

    case DAVEOS_SYS_ADDR_WAIT: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      auto r = Process::addr_wait(static_cast<uintptr_t>(a0),
                                  static_cast<uintptr_t>(a1),
                                  static_cast<size_t>(a2),
                                  static_cast<int64_t>(a3));
      if (kis_block(r)) {
        int64_t w = thread_wait_io();
        /* ADDR_WAIT ABI: 0 = woken/spurious, 1 = timeout, -1 = fault/inval. */
        result = (w == -DAVEOS_EINTR) ? 0 : w;
        break;
      }
      if (!r) {
        result = -DAVEOS_EINVAL;
      } else {
        result = *r;
      }
      break;
    }

    case __NR_futex: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      const uint64_t op = static_cast<uint64_t>(a1);
      const int cmd = static_cast<int>(op & DAVEOS_FUTEX_CMD_MASK);
      if ((static_cast<uintptr_t>(a0) & 3) != 0) {
        result = -DAVEOS_EINVAL; /* futex words are 4-byte aligned */
        break;
      }
      /* FUTEX_PRIVATE stays on the virtual key. Otherwise a MAP_SHARED
       * page is matched by physical address across processes. */
      const bool cross = (op & DAVEOS_FUTEX_PRIVATE) == 0;
      const bool bitset = cmd == DAVEOS_FUTEX_WAIT_BITSET ||
                          cmd == DAVEOS_FUTEX_WAKE_BITSET;
      if (!bitset && cmd != DAVEOS_FUTEX_WAIT && cmd != DAVEOS_FUTEX_WAKE) {
        result = -DAVEOS_ENOSYS;
        break;
      }
      const bool realtime = (op & DAVEOS_FUTEX_CLOCK_REALTIME) != 0;
      if (realtime && cmd != DAVEOS_FUTEX_WAIT_BITSET) {
        result = -DAVEOS_ENOSYS;
        break;
      }
      const uint32_t mask = bitset ? static_cast<uint32_t>(a5) : ~uint32_t{0};
      if (mask == 0) {
        result = -DAVEOS_EINVAL;
        break;
      }
      if (cmd == DAVEOS_FUTEX_WAIT || cmd == DAVEOS_FUTEX_WAIT_BITSET) {
        int64_t timeout_us = -1;
        if (a3 != 0) {
          uint8_t ts[16]{};
          if (!UAccess::copyin(ts, static_cast<uintptr_t>(a3), sizeof(ts))) {
            result = -DAVEOS_EFAULT;
            break;
          }
          int64_t sec = 0;
          int64_t nsec = 0;
          memcpy(&sec, ts, sizeof(sec));
          memcpy(&nsec, ts + sizeof(sec), sizeof(nsec));
          if (sec < 0 || nsec < 0 || nsec >= 1000000000) {
            result = -DAVEOS_EINVAL;
            break;
          }
          /* WAIT takes a relative duration; WAIT_BITSET takes an absolute
           * deadline. Subtract before limiting the scheduler tick count. */
          if (bitset) {
            const uint64_t now = realtime ? timer.realtime_ns()
                                          : Ns::apply_monotonic(timer.monotonic_ns());
            sec -= static_cast<int64_t>(now / 1000000000);
            nsec -= static_cast<int64_t>(now % 1000000000);
            if (nsec < 0) {
              --sec;
              nsec += 1000000000;
            }
          }
          constexpr int64_t max_us = INT64_C(10000000000000);
          timeout_us = sec < 0 ? 0 : sec >= max_us / 1000000 ? max_us
                                   : sec * 1000000 + (nsec + 999) / 1000;
        }
        auto r = Process::futex_wait(static_cast<uintptr_t>(a0),
                                     static_cast<uint32_t>(a2), timeout_us,
                                     cross, mask);
        if (kis_block(r)) {
          result = thread_wait_io();
          break;
        }
        /* Success without parking only happens for a zero timeout. */
        result = r ? -DAVEOS_ETIMEDOUT : futex_error(r.error());
      } else {
        auto r = Process::futex_wake(static_cast<uintptr_t>(a0),
                                     static_cast<int32_t>(a2), cross, mask);
        result = r ? *r : futex_error(r.error());
      }
      break;
    }

    case DAVEOS_SYS_ADDR_WAKE: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      auto r = Process::addr_wake(static_cast<uintptr_t>(a0),
                                  static_cast<int>(a1));
      result = r ? *r : -1;
      break;
    }

    case DAVEOS_SYS_HARDWARE_CONCURRENCY:
      result = g_cpu_count == 0 ? 1 : static_cast<int64_t>(g_cpu_count);
      break;

    case DAVEOS_SYS_MONOTONIC_TIME:
      result = sys_monotonic_time(tf, static_cast<uintptr_t>(a0));
      break;

    case DAVEOS_SYS_REALTIME_TIME:
      result = sys_realtime_time(tf, static_cast<uintptr_t>(a0));
      break;

    case __NR_getpid:
      result = Process::current != nullptr
                   ? static_cast<int64_t>(Ns::visible_pid(Process::current))
                   : -1;
      break;

    case __NR_getppid:
      result =
          (Process::current != nullptr && Process::current->parent != nullptr)
              ? static_cast<int64_t>(Ns::pid_in(Process::current->parent,
                                                Ns::current_pid()))
              : 0;
      break;

    case __NR_gettid:
      /* Abseil calls this on startup. The main thread's tid is the pid. */
      if (scheduler.current != nullptr && scheduler.current->tid != 0) {
        result = static_cast<int64_t>(scheduler.current->tid);
      } else if (Process::current != nullptr) {
        result = static_cast<int64_t>(Process::current->id);
      } else {
        result = -DAVEOS_ESRCH;
      }
      break;

    case DAVEOS_SYS_GETHOSTNAME: {
      if (!trap_from_el0(tf)) {
        result = -DAVEOS_EINVAL;
        break;
      }
      if (a1 == 0) {
        result = -DAVEOS_EINVAL;
        break;
      }
      const char* host = Uts::nodename();
      size_t n = strlen(host) + 1; /* include NUL */
      if (static_cast<uint64_t>(a1) < n) {
        n = static_cast<size_t>(a1);
      }
      if (!UAccess::copyout(static_cast<uintptr_t>(a0), host, n)) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = 0;
      break;
    }

    case __NR_uname:
      result = sys_uname(tf, static_cast<uintptr_t>(a0));
      break;

    case __NR_clone: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      /* fork is clone(SIGCHLD, 0, …); full clone uses the Linux arg order. */
      {
        auto r = Process::clone(
            *tf, static_cast<uint64_t>(a0), static_cast<uintptr_t>(a1),
            static_cast<uintptr_t>(a2), static_cast<uintptr_t>(a3),
            static_cast<uintptr_t>(a4));
        if (kis_block(r)) {
          uint64_t ret = scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
          if (trace_exit) {
            Ptrace::syscall_exit();
          }
          return ret;
        }
        result = r ? *r : clone_error(r.error());
      }
      break;
    }

    case __NR_clone3: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      /* struct clone_args: 8 u64 fields (v0, 64 bytes) + cgroup (88 bytes). */
      constexpr size_t k_clone_args_min = 64;
      constexpr size_t k_clone_args_max = 88;
      const size_t size = static_cast<size_t>(a1);
      if (size < k_clone_args_min || size > k_clone_args_max) {
        result = -DAVEOS_EINVAL;
        break;
      }
      uint64_t fields[11]{};
      if (!UAccess::copyin(fields, static_cast<uintptr_t>(a0), size)) {
        result = -DAVEOS_EFAULT;
        break;
      }
      /* fields: flags, pidfd, child_tid, parent_tid, exit_signal, stack,
       * stack_size, tls. The exit signal shares no bits with the flags. */
      const uint64_t exit_signal = fields[4];
      const uint64_t stack = fields[5];
      const uint64_t stack_size = fields[6];
      if (exit_signal > 0xffu ||
          (fields[0] & 0xffu & ~kCloneNewTime) != 0) {
        result = -DAVEOS_EINVAL;
        break;
      }
      if (stack != 0 && (stack_size == 0 || stack + stack_size < stack)) {
        result = -DAVEOS_EINVAL;
        break;
      }
      Process::CloneArgs ca;
      ca.ns_flags = fields[0] & kNsCloneMask;
      ca.flags = (fields[0] & ~kNsCloneMask) | exit_signal;
      ca.pidfd = static_cast<uintptr_t>(fields[1]);
      ca.child_tid = static_cast<uintptr_t>(fields[2]);
      ca.parent_tid = static_cast<uintptr_t>(fields[3]);
      ca.child_stack = stack != 0 ? static_cast<uintptr_t>(stack + stack_size) : 0;
      ca.tls = static_cast<uintptr_t>(fields[7]);
      if ((fields[0] & DAVEOS_CLONE_INTO_CGROUP) != 0) {
        if (size < 88) {
          result = -DAVEOS_EINVAL;
          break;
        }
        ca.flags |= DAVEOS_CLONE_INTO_CGROUP;
        ca.cgroup_fd = static_cast<int>(fields[10]);
      }
      auto r = Process::clone_args(*tf, ca);
      if (kis_block(r)) {
        uint64_t ret = scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
        if (trace_exit) {
          Ptrace::syscall_exit();
        }
        return ret;
      }
      result = r ? *r : clone_error(r.error());
      break;
    }

    case __NR_ptrace: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Ptrace::sys_ptrace(a0, a1, a2, a3);
      break;
    }

    case __NR_wait4: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      do {
        auto r = Process::waitpid_el0(a0 <= 0 ? 0u : static_cast<uint32_t>(a0),
                                      static_cast<uintptr_t>(a1),
                                      static_cast<int>(a2));
        result = kis_block(r) ? thread_wait_io() : kresult_to_errno(r);
      } while (result == Ptrace::kRetryWait);
      if (result >= 0 && a3 != 0) {
        /* Linux struct rusage is 144 bytes on aarch64. CPU times are not
         * tracked per process yet; the rest of the record is zero. */
        int64_t ru = sys_getrusage(tf, 0, static_cast<uintptr_t>(a3));
        if (ru < 0) {
          result = ru;
        }
      }
      break;
    }

    case __NR_brk:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kresult_to_errno(
          Process::current->brk(static_cast<uintptr_t>(a0)));
      break;

    case __NR_execve:
    case __NR_execveat: {
      result = sys_execve(tf, number == __NR_execveat, a0, a1, a2, a3, a4);
      if (result == 0) {
        if (Ptrace::maybe_exec_event(Process::current)) {
          /* The exec stop parks this thread. Block here, on this thread's
           * kernel stack, so the code below runs as this thread once the
           * tracer resumes it. block_switch returns another thread's frame
           * with that thread current: returning tf after it would restore
           * this frame under the other thread's address space and SP, and
           * the exit stop would be reported for the wrong process. */
          thread_block();
        }
        if (trace_exit) {
          Ptrace::syscall_exit();
        }
        /* tf rewritten for the new image; do not clobber x0 again. */
        return reinterpret_cast<uint64_t>(tf);
      }
      break;
    }

    case __NR_kill:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      /* pid > 0: process; pid == 0: caller's pgrp; pid < 0: pgrp -pid. */
      if (static_cast<int64_t>(a0) < 0) {
        uint32_t pgid = 0u - static_cast<uint32_t>(a0);
        if (Ns::current_pid()->level() != 0) {
          Process* group = Ns::find_visible(pgid);
          if (!group) {
            result = -DAVEOS_ESRCH;
            break;
          }
          pgid = group->id;
        }
        result = kstatus_to_errno(
            Process::kill_pgrp(pgid, static_cast<int>(a1), /*from_user=*/true));
      } else if (a0 == 0) {
        result = kstatus_to_errno(Process::kill_pgrp(
            Process::current->pgid(), static_cast<int>(a1),
            /*from_user=*/true));
      } else {
        Process* target = Ns::find_visible(static_cast<uint32_t>(a0));
        result = target == nullptr
                     ? -DAVEOS_ESRCH
                     : kstatus_to_errno(Process::kill(
                           target->id, static_cast<int>(a1),
                           /*from_user=*/true));
      }
      break;

    case __NR_tgkill: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      auto st = Process::tkill(static_cast<uint32_t>(a0),
                               static_cast<uint32_t>(a1),
                               static_cast<int>(a2));
      if (!st) {
        result = st.error() == KError::NotFound ? -DAVEOS_ESRCH : -DAVEOS_EINVAL;
      } else {
        result = 0;
      }
      break;
    }

    case __NR_rt_sigaction:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(
          Process::sigaction(static_cast<int>(a0),
                             static_cast<uintptr_t>(a1),
                             static_cast<uintptr_t>(a2)));
      break;

    case __NR_rt_sigreturn: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      auto st = Process::sigreturn(*tf);
      if (st) {
        SigDeliver d = Process::deliver_signals(tf);
        if (d == SigDeliver::Exited || d == SigDeliver::Stopped) {
          return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
        }
        /* Registers restored (or a new handler armed); do not clobber x0. */
        return reinterpret_cast<uint64_t>(tf);
      }
      result = kstatus_to_errno(st);
      break;
    }

    case __NR_rt_sigprocmask:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(
          Process::sigprocmask(static_cast<int>(a0),
                               static_cast<uintptr_t>(a1),
                               static_cast<uintptr_t>(a2)));
      break;

    case __NR_sigaltstack:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(
          Process::sigaltstack(static_cast<uintptr_t>(a0),
                               static_cast<uintptr_t>(a1)));
      break;

    case __NR_mlock:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::current->mlock(
          static_cast<uintptr_t>(a0), static_cast<size_t>(a1)));
      break;

    case __NR_munlock:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::current->munlock(
          static_cast<uintptr_t>(a0), static_cast<size_t>(a1)));
      break;

    case __NR_mlockall:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(
          Process::current->mlockall(static_cast<int>(a0)));
      break;

    case __NR_munlockall:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::current->munlockall());
      break;

    case __NR_fchownat:
      result = kstatus_to_errno(sys_chown(
          tf, static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<uint32_t>(a2),
          static_cast<uint32_t>(a3),
          /* follow unless AT_SYMLINK_NOFOLLOW */ (a4 & 0x100) == 0));
      break;

    case __NR_setpgid:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      if (a0 < 0 || a1 < 0) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::setpgid(static_cast<uint32_t>(a0),
                                static_cast<uint32_t>(a1));
      break;

    case __NR_getpgid:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::getpgid(static_cast<uint32_t>(a0));
      break;

    case __NR_setpriority:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::setpriority(static_cast<int>(a0),
                                    static_cast<uint32_t>(a1),
                                    static_cast<int>(a2));
      break;

    case __NR_getpriority:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::getpriority(static_cast<int>(a0),
                                    static_cast<uint32_t>(a1));
      break;

    case __NR_sched_setscheduler: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      int prio = 0;
      if (a2 == 0 ||
          !UAccess::copyin(&prio, static_cast<uintptr_t>(a2), sizeof(prio))) {
        result = a2 == 0 ? -DAVEOS_EINVAL : -DAVEOS_EFAULT;
        break;
      }
      result = Process::sched_setscheduler(static_cast<uint32_t>(a0),
                                           static_cast<int>(a1), prio);
      break;
    }

    case __NR_sched_getscheduler:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::sched_getscheduler(static_cast<uint32_t>(a0));
      break;

    case __NR_sched_setattr:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::sched_setattr(static_cast<int32_t>(a0),
                                      static_cast<uintptr_t>(a1),
                                      static_cast<uint32_t>(a2));
      break;

    case __NR_sched_getattr:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::sched_getattr(static_cast<int32_t>(a0),
                                      static_cast<uintptr_t>(a1),
                                      static_cast<uint32_t>(a2),
                                      static_cast<uint32_t>(a3));
      break;

    case __NR_sched_getparam:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::sched_getparam(static_cast<uint32_t>(a0),
                                       static_cast<uintptr_t>(a1));
      break;

    case __NR_sched_setparam:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::sched_setparam(static_cast<uint32_t>(a0),
                                       static_cast<uintptr_t>(a1));
      break;

    case __NR_sched_get_priority_max: {
      int const policy = static_cast<int>(a0);
      if (policy == static_cast<int>(SCHED_FIFO) ||
          policy == static_cast<int>(SCHED_RR)) {
        result = 99;
      } else if (policy == static_cast<int>(SCHED_OTHER)) {
        result = 0;
      } else {
        result = -DAVEOS_EINVAL;
      }
      break;
    }

    case __NR_sched_get_priority_min: {
      int const policy = static_cast<int>(a0);
      if (policy == static_cast<int>(SCHED_FIFO) ||
          policy == static_cast<int>(SCHED_RR)) {
        result = 1;
      } else if (policy == static_cast<int>(SCHED_OTHER)) {
        result = 0;
      } else {
        result = -DAVEOS_EINVAL;
      }
      break;
    }

    case __NR_sched_rr_get_interval:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::sched_rr_get_interval(static_cast<uint32_t>(a0),
                                              static_cast<uintptr_t>(a1));
      break;

    case __NR_capget:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::cap_get(static_cast<uintptr_t>(a0),
                                static_cast<uintptr_t>(a1));
      break;

    case __NR_capset:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::cap_set(static_cast<uintptr_t>(a0),
                                static_cast<uintptr_t>(a1));
      break;

    case __NR_prctl:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::prctl(static_cast<int>(a0), static_cast<uint64_t>(a1),
                              static_cast<uint64_t>(a2),
                              static_cast<uint64_t>(a3),
                              static_cast<uint64_t>(a4));
      break;

    case __NR_sched_setaffinity:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::set_affinity(static_cast<uint32_t>(a0),
                                     static_cast<size_t>(a1),
                                     static_cast<uintptr_t>(a2));
      break;

    case __NR_sched_getaffinity:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::get_affinity(static_cast<uint32_t>(a0),
                                     static_cast<size_t>(a1),
                                     static_cast<uintptr_t>(a2));
      break;

    case __NR_reboot: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      if (Process::current->euid() != 0) {
        result = -DAVEOS_EINVAL; /* EPERM */
        break;
      }
      if (static_cast<uint32_t>(a0) != DAVEOS_LINUX_REBOOT_MAGIC1 ||
          static_cast<uint32_t>(a1) != DAVEOS_LINUX_REBOOT_MAGIC2) {
        result = -DAVEOS_EINVAL;
        break;
      }
      uint32_t cmd = static_cast<uint32_t>(a2);
      if (cmd == DAVEOS_LINUX_REBOOT_CMD_RESTART ||
          cmd == DAVEOS_LINUX_REBOOT_CMD_HALT ||
          cmd == DAVEOS_LINUX_REBOOT_CMD_POWER_OFF) {
        (void)vfs.sync();
        uart.puts(cmd == DAVEOS_LINUX_REBOOT_CMD_RESTART ? "rebooting\n"
                                                         : "halting\n");
        /* QEMU cocoa frees keyboard state as soon as PSCI exits the VM.
         * Stay up long enough for the Return key-up (SCHED_HZ is 100). */
        scheduler.delay(50);
        if (cmd == DAVEOS_LINUX_REBOOT_CMD_RESTART) {
          cpu_reboot();
        }
        cpu_power_off();
      }
      result = -DAVEOS_EINVAL;
      break;
    }

    case __NR_syslog: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = klog.syslog(static_cast<int>(a0), static_cast<uintptr_t>(a1),
                           a2);
      break;
    }

    case __NR_mq_open:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::current->fds.mq_open(
          static_cast<uintptr_t>(a0), static_cast<int>(a1),
          static_cast<uint32_t>(a2), static_cast<uintptr_t>(a3));
      break;

    case __NR_mq_unlink:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::current->fds.mq_unlink(static_cast<uintptr_t>(a0));
      break;

    case __NR_mq_timedsend:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::current->fds.mq_timedsend(
          static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<size_t>(a2), static_cast<unsigned>(a3),
          static_cast<uintptr_t>(a4));
      break;

    case __NR_mq_timedreceive:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::current->fds.mq_timedreceive(
          static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<size_t>(a2), static_cast<uintptr_t>(a3),
          static_cast<uintptr_t>(a4));
      break;

    case __NR_mq_notify:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::current->fds.mq_notify(static_cast<int>(a0),
                                               static_cast<uintptr_t>(a1));
      break;

    case __NR_msgget:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = sysv_msgget(static_cast<int>(a0), static_cast<int>(a1));
      break;
    case __NR_msgctl:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = sysv_msgctl(static_cast<int>(a0), static_cast<int>(a1),
                           static_cast<uintptr_t>(a2));
      break;
    case __NR_msgrcv:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = sysv_msgrcv(static_cast<int>(a0), static_cast<uintptr_t>(a1),
                           static_cast<uint64_t>(a2), a3, static_cast<int>(a4));
      break;
    case __NR_msgsnd:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = sysv_msgsnd(static_cast<int>(a0), static_cast<uintptr_t>(a1),
                           static_cast<uint64_t>(a2), static_cast<int>(a3));
      break;
    case __NR_semget:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = sysv_semget(static_cast<int>(a0), static_cast<int>(a1),
                           static_cast<int>(a2));
      break;
    case __NR_semctl:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = sysv_semctl(static_cast<int>(a0), static_cast<int>(a1),
                           static_cast<int>(a2), static_cast<uintptr_t>(a3));
      break;
    case __NR_semtimedop:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = sysv_semtimedop(static_cast<int>(a0), static_cast<uintptr_t>(a1),
                               static_cast<uint64_t>(a2),
                               static_cast<uintptr_t>(a3));
      break;
    case __NR_semop:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = sysv_semop(static_cast<int>(a0), static_cast<uintptr_t>(a1),
                          static_cast<uint64_t>(a2));
      break;
    case __NR_shmget:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = sysv_shmget(static_cast<int>(a0), static_cast<uint64_t>(a1),
                           static_cast<int>(a2));
      break;
    case __NR_shmctl:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = sysv_shmctl(static_cast<int>(a0), static_cast<int>(a1),
                           static_cast<uintptr_t>(a2));
      break;
    case __NR_shmat:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = sysv_shmat(static_cast<int>(a0), static_cast<uintptr_t>(a1),
                          static_cast<int>(a2));
      break;
    case __NR_shmdt:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = sysv_shmdt(static_cast<uintptr_t>(a0));
      break;

    case __NR_mq_getsetattr:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::current->fds.mq_getsetattr(
          static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<uintptr_t>(a2));
      break;

    case __NR_signalfd4: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      uint64_t mask = 0;
      size_t sizemask = static_cast<size_t>(a2);
      if (a1 == 0 || (sizemask != 8 && sizemask != 128)) {
        result = -DAVEOS_EINVAL;
        break;
      }
      if (!UAccess::copyin(&mask, static_cast<uintptr_t>(a1), 8)) {
        result = -DAVEOS_EFAULT;
        break;
      }
      result = kresult_to_errno(Process::current->fds.signalfd(
          static_cast<int>(a0), mask, static_cast<uint32_t>(a3)));
      break;
    }

    case __NR_vhangup: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      uint32_t rdev = Process::current->ctty_rdev();
      if (rdev != 0) {
        Process::signal_ctty(rdev, DAVEOS_SIGHUP);
      }
      result = 0;
      break;
    }

    case __NR_unshare: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Ns::unshare(static_cast<uint64_t>(a0)));
      break;
    }

    case __NR_setns: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(
          Ns::setns(static_cast<int>(a0), static_cast<int>(a1)));
      break;
    }

    case __NR_inotify_init1:
      result = kresult_to_errno(
          sys_inotify_init1(tf, static_cast<uint32_t>(a0)));
      break;

    case __NR_inotify_add_watch:
      result = kresult_to_errno(sys_inotify_add_watch(
          tf, static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<uint32_t>(a2)));
      break;

    case __NR_inotify_rm_watch:
      result = kstatus_to_errno(sys_inotify_rm_watch(
          tf, static_cast<int>(a0), static_cast<int>(a1)));
      break;

    case __NR_eventfd2:
      result = kresult_to_errno(
          sys_eventfd(tf, static_cast<uint64_t>(a0),
                      static_cast<uint32_t>(a1)));
      break;

    case __NR_timerfd_create:
      result = kresult_to_errno(
          sys_timerfd_create(tf, static_cast<int>(a0),
                             static_cast<uint32_t>(a1)));
      break;

    case __NR_timerfd_settime:
      result = kstatus_to_errno(
          sys_timerfd_settime(tf, static_cast<int>(a0), static_cast<int>(a1),
                              static_cast<uintptr_t>(a2),
                              static_cast<uintptr_t>(a3)));
      break;

    case __NR_timerfd_gettime:
      result = kstatus_to_errno(
          sys_timerfd_gettime(tf, static_cast<int>(a0),
                              static_cast<uintptr_t>(a1)));
      break;

    case __NR_ppoll: {
      /* Linux ppoll(fds, nfds, timespec*, sigset*); convert timeout to ms. */
      int timeout_ms = -1;
      if (a2 != 0) {
        struct {
          int64_t tv_sec;
          int64_t tv_nsec;
        } ts{};
        if (!UAccess::copyin(&ts, static_cast<uintptr_t>(a2), sizeof(ts))) {
          result = -DAVEOS_EINVAL;
          break;
        }
        if (ts.tv_sec < 0 || ts.tv_nsec < 0) {
          result = -DAVEOS_EINVAL;
          break;
        }
        int64_t ms = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        if (ms > 0x7fffffff) {
          ms = 0x7fffffff;
        }
        timeout_ms = static_cast<int>(ms);
      }
      (void)a3; /* sigmask ignored */
      result = kresult_to_errno(
          sys_poll(tf, static_cast<uintptr_t>(a0),
                   static_cast<unsigned>(a1), timeout_ms));
      break;
    }

    case DAVEOS_SYS_SELECT:
      result = kresult_to_errno(
          sys_select(tf, static_cast<int>(a0), static_cast<uintptr_t>(a1),
                     static_cast<uintptr_t>(a2), static_cast<uintptr_t>(a3),
                     static_cast<uintptr_t>(a4)));
      break;

    case __NR_pselect6: {
      /* pselect6(nfds, r, w, e, timespec*, sigmask_pack). The sigmask is
       * ignored, matching the existing ppoll handler. */
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      int timeout_ms = -1;
      if (a4 != 0) {
        struct {
          int64_t tv_sec;
          int64_t tv_nsec;
        } ts{};
        if (!UAccess::copyin(&ts, static_cast<uintptr_t>(a4), sizeof(ts))) {
          result = -DAVEOS_EFAULT;
          break;
        }
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000) {
          result = -DAVEOS_EINVAL;
          break;
        }
        int64_t ms = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        if (ms > 0x7fffffff) {
          ms = 0x7fffffff;
        }
        timeout_ms = static_cast<int>(ms);
      }
      (void)a5;
      result = kresult_to_errno(Process::current->fds.select_timeout(
          static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<uintptr_t>(a2), static_cast<uintptr_t>(a3), timeout_ms));
      break;
    }

    case __NR_splice: {
      /* Copy bytes between two descriptors through a user bounce page. */
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      int fd_in = static_cast<int>(a0);
      int fd_out = static_cast<int>(a2);
      size_t len = static_cast<size_t>(a4);
      KRefPtr<File> in = Process::current->fds.file_ref(fd_in);
      KRefPtr<File> out = Process::current->fds.file_ref(fd_out);
      if (!in || !out) {
        result = -DAVEOS_EBADF;
        break;
      }
      if (len == 0) {
        result = 0;
        break;
      }
      if (len > 65536) {
        len = 65536;
      }
      auto mapped = Process::current->mmap(
          0, 65536, DAVEOS_PROT_READ | DAVEOS_PROT_WRITE,
          DAVEOS_MAP_PRIVATE | DAVEOS_MAP_ANONYMOUS, -1, 0);
      if (!mapped) {
        result = kresult_to_errno(mapped);
        break;
      }
      uintptr_t bounce = static_cast<uintptr_t>(*mapped);
      int64_t nread;
      if (a1 != 0) {
        int64_t off = 0;
        if (!UAccess::copyin(&off, static_cast<uintptr_t>(a1), sizeof(off)) ||
            off < 0) {
          (void)Process::current->munmap(bounce, 65536);
          result = off < 0 ? -DAVEOS_EINVAL : -DAVEOS_EFAULT;
          break;
        }
        if (!in->seekable()) {
          (void)Process::current->munmap(bounce, 65536);
          result = -DAVEOS_ESPIPE;
          break;
        }
        auto r = in->pread(bounce, len, static_cast<size_t>(off));
        nread = io_errno(r, fd_in);
        if (nread > 0) {
          off += nread;
          if (!UAccess::copyout(static_cast<uintptr_t>(a1), &off, sizeof(off))) {
            (void)Process::current->munmap(bounce, 65536);
            result = -DAVEOS_EFAULT;
            break;
          }
        }
      } else {
        auto r = in->read(bounce, len);
        nread = io_errno(r, fd_in);
      }
      if (nread <= 0) {
        (void)Process::current->munmap(bounce, 65536);
        result = nread;
        break;
      }
      int64_t nwritten;
      if (a3 != 0) {
        int64_t off = 0;
        if (!UAccess::copyin(&off, static_cast<uintptr_t>(a3), sizeof(off)) ||
            off < 0) {
          (void)Process::current->munmap(bounce, 65536);
          result = off < 0 ? -DAVEOS_EINVAL : -DAVEOS_EFAULT;
          break;
        }
        if (!out->seekable()) {
          (void)Process::current->munmap(bounce, 65536);
          result = -DAVEOS_ESPIPE;
          break;
        }
        auto r = out->pwrite(bounce, static_cast<size_t>(nread),
                             static_cast<size_t>(off));
        nwritten = io_errno(r, fd_out);
        if (nwritten > 0) {
          off += nwritten;
          if (!UAccess::copyout(static_cast<uintptr_t>(a3), &off, sizeof(off))) {
            (void)Process::current->munmap(bounce, 65536);
            result = -DAVEOS_EFAULT;
            break;
          }
        }
      } else {
        auto r = out->write(bounce, static_cast<size_t>(nread));
        nwritten = io_errno(r, fd_out);
      }
      (void)Process::current->munmap(bounce, 65536);
      result = nwritten;
      break;
    }

    case __NR_epoll_create1:
      result = kresult_to_errno(
          sys_epoll_create1(tf, static_cast<uint32_t>(a0)));
      break;

    case __NR_epoll_ctl:
      result = kstatus_to_errno(
          sys_epoll_ctl(tf, static_cast<int>(a0), static_cast<int>(a1),
                        static_cast<int>(a2), static_cast<uintptr_t>(a3)));
      break;

    case __NR_epoll_pwait:
      result = kresult_to_errno(
          sys_epoll_wait(tf, static_cast<int>(a0),
                         static_cast<uintptr_t>(a1), static_cast<int>(a2),
                         static_cast<int>(a3)));
      break;

    case DAVEOS_SYS_SENDFD: {
      auto st = sys_sendfd(tf, static_cast<int>(a0), static_cast<int>(a1));
      result = kis_block(st) ? thread_wait_io() : kstatus_to_errno(st);
      break;
    }

    case DAVEOS_SYS_RECVFD: {
      auto r = sys_recvfd(tf, static_cast<int>(a0));
      result = kis_block(r) ? thread_wait_io() : kresult_to_errno(r);
      break;
    }

    case DAVEOS_SYS_GETPROCS:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kresult_to_errno(Process::getprocs(
          static_cast<uintptr_t>(a0), static_cast<int>(a1)));
      break;

    case __NR_mount:
      result = kstatus_to_errno(sys_mount(
          tf, static_cast<uintptr_t>(a0), static_cast<uintptr_t>(a1),
          static_cast<uintptr_t>(a2), static_cast<uint64_t>(a3),
          static_cast<uintptr_t>(a4)));
      break;

    case __NR_umount2:
      result = kstatus_to_errno(
          sys_umount(tf, static_cast<uintptr_t>(a0), static_cast<int>(a1)));
      break;

    case DAVEOS_SYS_GETMOUNTS:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kresult_to_errno(
          vfs.getmounts(static_cast<uintptr_t>(a0), static_cast<int>(a1)));
      break;

    case DAVEOS_SYS_STATFS:
      result = kstatus_to_errno(sys_statfs(
          tf, static_cast<uintptr_t>(a0), static_cast<uintptr_t>(a1)));
      break;

    case DAVEOS_SYS_SUBSPACE_OPEN: {
      auto r = sys_subspace_open(tf, static_cast<uintptr_t>(a0),
                                 static_cast<size_t>(a1),
                                 static_cast<uintptr_t>(a2),
                                 static_cast<size_t>(a3));
      result = kis_block(r) ? thread_wait_io() : kresult_to_errno(r);
      break;
    }

    case DAVEOS_SYS_SUBSPACE_CALL: {
      auto r = sys_subspace_call(tf, static_cast<uintptr_t>(a0),
                                 static_cast<size_t>(a1),
                                 static_cast<uintptr_t>(a2),
                                 static_cast<size_t>(a3),
                                 static_cast<uintptr_t>(a4),
                                 static_cast<size_t>(a5));
      result = kis_block(r) ? thread_wait_io() : kresult_to_errno(r);
      break;
    }

    case DAVEOS_SYS_SUBSPACE_CLOSE:
      result = kstatus_to_errno(
          sys_subspace_close(tf, static_cast<int64_t>(a0)));
      break;

    case __NR_prlimit64:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::prlimit64(
          static_cast<uint32_t>(a0), static_cast<int>(a1),
          static_cast<uintptr_t>(a2), static_cast<uintptr_t>(a3)));
      break;

    case DAVEOS_SYS_GETMEMINFO: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      DaveOsMemInfo info{};
      info.page_size = PAGE_SIZE;
      info.total_pages = pmm.total_count();
      info.free_pages = pmm.free_count();
      if (!UAccess::copyout(static_cast<uintptr_t>(a0), &info, sizeof(info))) {
        result = -DAVEOS_EFAULT;
        break;
      }
      result = 0;
      break;
    }

    case DAVEOS_SYS_SYSLIMIT:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::syslimit(
          static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<uintptr_t>(a2)));
      break;

    case DAVEOS_SYS_DLOPEN:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = dl_errno(
          Process::dlopen(static_cast<uintptr_t>(a0), static_cast<int>(a1)));
      break;

    case DAVEOS_SYS_DLSYM:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = dl_errno(
          Process::dlsym(static_cast<uintptr_t>(a0),
                         static_cast<uintptr_t>(a1)));
      break;

    case DAVEOS_SYS_DLCLOSE:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = dl_errno(Process::dlclose(static_cast<uintptr_t>(a0),
                                        static_cast<uintptr_t>(a1)));
      break;

    case DAVEOS_SYS_EXEC_PROFILE: {
      Process* p = Process::current;
      if (!trap_from_el0(tf) || p == nullptr || a1 != sizeof(DaveOsExecProfile)) {
        result = -DAVEOS_EINVAL;
        break;
      }
      auto stats = p->exec_profile(a2 != 0);
      result = kstatus_to_errno(UAccess::copyout(
          static_cast<uintptr_t>(a0), &stats, sizeof(stats)));
      break;
    }

    case DAVEOS_SYS_EXEC_TOUCHMAP: {
      Process* p = Process::current;
      if (!trap_from_el0(tf) || p == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      auto n = p->exec_touchmap(static_cast<uintptr_t>(a0),
                               static_cast<size_t>(a1));
      result = kresult_to_errno(n);
      break;
    }

    case DAVEOS_SYS_DL_ITERATE:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = dl_errno(Process::dliterate(static_cast<int64_t>(a0),
                                          static_cast<uintptr_t>(a1)));
      break;

    case DAVEOS_SYS_DLREGISTER:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = dl_errno(Process::dlregister(
          static_cast<uintptr_t>(a0), static_cast<uintptr_t>(a1),
          static_cast<uintptr_t>(a2), static_cast<uintptr_t>(a3)));
      break;

    case __NR_clock_gettime:
      result = kstatus_to_errno(sys_clock_gettime(
          tf, static_cast<int>(a0), static_cast<uintptr_t>(a1)));
      break;

    case __NR_clock_settime:
      result = kstatus_to_errno(sys_clock_settime(
          tf, static_cast<int>(a0), static_cast<uintptr_t>(a1)));
      break;

    case __NR_gettimeofday:
      result = kstatus_to_errno(sys_gettimeofday(
          tf, static_cast<uintptr_t>(a0), static_cast<uintptr_t>(a1)));
      break;

    case __NR_settimeofday:
      result = kstatus_to_errno(sys_settimeofday(
          tf, static_cast<uintptr_t>(a0), static_cast<uintptr_t>(a1)));
      break;

    case __NR_clock_getres:
      result = kstatus_to_errno(sys_clock_getres(
          tf, static_cast<int>(a0), static_cast<uintptr_t>(a1)));
      break;

    case __NR_getcpu:
      result = kstatus_to_errno(sys_getcpu(
          tf, static_cast<uintptr_t>(a0), static_cast<uintptr_t>(a1),
          static_cast<uintptr_t>(a2)));
      break;

    case __NR_setsid:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kresult_to_errno(Process::setsid());
      break;

    case __NR_getuid:
      result = Process::current != nullptr
                   ? static_cast<int64_t>(Ns::map_uid_out(
                         Process::current, Process::current->uid()))
                   : -1;
      break;

    case __NR_geteuid:
      result = Process::current != nullptr
                   ? static_cast<int64_t>(Ns::map_uid_out(
                         Process::current, Process::current->euid()))
                   : -1;
      break;

    case __NR_getgid:
      result = Process::current != nullptr
                   ? static_cast<int64_t>(Ns::map_gid_out(
                         Process::current, Process::current->gid()))
                   : -1;
      break;

    case __NR_getegid:
      result = Process::current != nullptr
                   ? static_cast<int64_t>(Ns::map_gid_out(
                         Process::current, Process::current->egid()))
                   : -1;
      break;

    case __NR_getgroups:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kresult_to_errno(
          Process::getgroups(static_cast<uintptr_t>(a1), static_cast<int>(a0)));
      break;

    case __NR_setuid:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::setuid(static_cast<uint32_t>(a0)));
      break;

    case DAVEOS_SYS_SETEUID:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::seteuid(static_cast<uint32_t>(a0)));
      break;

    case __NR_setgid:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::setgid(static_cast<uint32_t>(a0)));
      break;

    case DAVEOS_SYS_SETEGID:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::setegid(static_cast<uint32_t>(a0)));
      break;

    case __NR_setresuid:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::setresuid(static_cast<uint32_t>(a0),
                                                   static_cast<uint32_t>(a1),
                                                   static_cast<uint32_t>(a2)));
      break;

    case __NR_setresgid:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::setresgid(static_cast<uint32_t>(a0),
                                                   static_cast<uint32_t>(a1),
                                                   static_cast<uint32_t>(a2)));
      break;

    case __NR_setgroups:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(
          Process::setgroups(static_cast<int>(a0), static_cast<uintptr_t>(a1)));
      break;

    case __NR_init_module:
      result = sys_init_module(tf, a0);
      break;

    case __NR_delete_module:
      result = sys_delete_module(tf, static_cast<uintptr_t>(a0));
      break;

    case DAVEOS_SYS_NETIF: {
      if (Ns::current_net() != Ns::init_net()) {
        result = -DAVEOS_EPERM;
        break;
      }
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      int op = static_cast<int>(a0);
      if (op == DAVEOS_NETIF_LIST) {
        result = sys_netif_list(a1, a2);
        break;
      }
      DaveOsNetIf nif{};
      if (!UAccess::copyin(&nif, static_cast<uintptr_t>(a1), sizeof(nif))) {
        result = -DAVEOS_EINVAL;
        break;
      }
      nif.name[sizeof(nif.name) - 1] = '\0';
      if (op == DAVEOS_NETIF_GET) {
        Ipv4::IfConfig cfg{};
        if (auto st = Ipv4::get_ifconfig(nif.name, cfg); !st) {
          result = kstatus_to_errno(st);
          break;
        }
        nif.addr = cfg.addr;
        nif.netmask = cfg.netmask;
        nif.gateway = cfg.gateway;
        Ipv6::IfConfig v6{};
        bool const v6_on =
            Ipv6::get_ifconfig(nif.name, v6) && v6.configured;
        nif.flags = netif_iff_flags(nif.name, cfg.configured, v6_on);
        result = UAccess::copyout(static_cast<uintptr_t>(a1), &nif, sizeof(nif))
                     ? 0
                     : -1;
      } else if (op == DAVEOS_NETIF_SET) {
        Ipv4::IfConfig cfg{};
        cfg.addr = nif.addr;
        cfg.netmask = nif.netmask;
        cfg.gateway = nif.gateway;
        cfg.configured = (nif.addr != 0);
        result = kstatus_to_errno(Ipv4::set_ifconfig(nif.name, cfg));
      } else {
        result = -DAVEOS_EINVAL;
      }
      break;
    }

    case DAVEOS_SYS_PING: {
      if (Ns::current_net() != Ns::init_net()) {
        result = -DAVEOS_EPERM;
        break;
      }
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(
          Ipv4::ping(static_cast<uint32_t>(a0), static_cast<uint32_t>(a1)));
      break;
    }

    case DAVEOS_SYS_PING6: {
      if (Ns::current_net() != Ns::init_net()) {
        result = -DAVEOS_EPERM;
        break;
      }
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      uint8_t addr[16]{};
      if (!UAccess::copyin(addr, static_cast<uintptr_t>(a0), sizeof(addr))) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(
          Ipv6::ping(addr, static_cast<uint32_t>(a1)));
      break;
    }

    case DAVEOS_SYS_NETIF6: {
      if (Ns::current_net() != Ns::init_net()) {
        result = -DAVEOS_EPERM;
        break;
      }
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      int op = static_cast<int>(a0);
      DaveOsNetIf6 nif{};
      if (!UAccess::copyin(&nif, static_cast<uintptr_t>(a1), sizeof(nif))) {
        result = -DAVEOS_EINVAL;
        break;
      }
      nif.name[sizeof(nif.name) - 1] = '\0';
      if (op == DAVEOS_NETIF_GET) {
        Ipv6::IfConfig cfg{};
        if (auto st = Ipv6::get_ifconfig(nif.name, cfg); !st) {
          result = kstatus_to_errno(st);
          break;
        }
        std::memcpy(nif.addr, cfg.addr, 16);
        std::memcpy(nif.gateway, cfg.gateway, 16);
        nif.prefix_len = cfg.prefix_len;
        nif.flags = cfg.configured ? 1u : 0u;
        result = UAccess::copyout(static_cast<uintptr_t>(a1), &nif, sizeof(nif))
                     ? 0
                     : -1;
      } else if (op == DAVEOS_NETIF_SET) {
        Ipv6::IfConfig cfg{};
        std::memcpy(cfg.addr, nif.addr, 16);
        std::memcpy(cfg.gateway, nif.gateway, 16);
        cfg.prefix_len = static_cast<uint8_t>(nif.prefix_len);
        cfg.has_gateway = false;
        for (uint8_t b : cfg.gateway) {
          if (b != 0) {
            cfg.has_gateway = true;
          }
        }
        cfg.configured = true;
        result = kstatus_to_errno(Ipv6::set_ifconfig(nif.name, cfg));
      } else {
        result = -DAVEOS_EINVAL;
      }
      break;
    }

    case DAVEOS_SYS_AIO: {
      result = aio_submit(tf, static_cast<uintptr_t>(a0));
      break;
    }

    case DAVEOS_SYS_NETSTAT:
      result = sys_netstat(tf, a0, a1);
      break;

    case __NR_pidfd_open: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kresult_to_errno(
          Process::pidfd_open(a0 <= 0 ? 0u : static_cast<uint32_t>(a0),
                              static_cast<unsigned>(a1)));
      break;
    }

    case __NR_pidfd_send_signal: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      /* a2=siginfo*, a3=flags ignored in this subset. */
      result = kstatus_to_errno(
          Process::pidfd_send_signal(static_cast<int>(a0), static_cast<int>(a1)));
      break;
    }

    case __NR_pidfd_getfd: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kresult_to_errno(Process::pidfd_getfd(
          static_cast<int>(a0), static_cast<int>(a1),
          static_cast<unsigned>(a2)));
      break;
    }

    case DAVEOS_SYS_PIDFD_GETFDS: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::pidfd_getfds(
          static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<size_t>(a2), static_cast<unsigned>(a3)));
      break;
    }

    case __NR_waitid: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      /* PidFd producers complete parked waiters with kRetryWait (see
       * PidFd::on_exit); re-run so the reap/copy happens in the waiter's
       * own context. */
      do {
        auto r = Process::waitid_el0(static_cast<int>(a0),
                                     static_cast<uint32_t>(a1),
                                     static_cast<uintptr_t>(a2),
                                     static_cast<int>(a3));
        result = kis_block(r) ? thread_wait_io() : kresult_to_errno(r);
      } while (result == Ptrace::kRetryWait);
      break;
    }

    case __NR_ioctl: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      auto ior = Process::current->fds.ioctl(
          static_cast<int>(a0), static_cast<unsigned long>(a1),
          static_cast<uintptr_t>(a2));
      /* Inval is an inappropriate request (or a bad descriptor). */
      if (kis_block(ior)) {
        result = thread_wait_io();
      } else if (!ior && ior.error() == KError::Inval) {
        result = -DAVEOS_ENOTTY;
      } else {
        result = kresult_to_errno(ior);
      }
      break;
    }

    case __NR_mmap: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      auto r = Process::current->mmap(static_cast<uintptr_t>(a0),
                                      static_cast<size_t>(a1),
                                      static_cast<int>(a2),
                                      static_cast<int>(a3),
                                      static_cast<int>(a4), a5);
      /* MAP_FIXED_NOREPLACE overlap: a distinct errno from the generic -1. */
      result = (!r && r.error() == KError::Exist) ? -DAVEOS_EEXIST
                                                  : kresult_to_errno(r);
      break;
    }

    case __NR_munmap:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(
          Process::current->munmap(static_cast<uintptr_t>(a0),
                                   static_cast<size_t>(a1)));
      break;

    case __NR_mprotect:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(
          Process::current->mprotect(static_cast<uintptr_t>(a0),
                                     static_cast<size_t>(a1),
                                     static_cast<int>(a2)));
      break;

    case __NR_madvise:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(
          Process::current->madvise(static_cast<uintptr_t>(a0),
                                    static_cast<size_t>(a1),
                                    static_cast<int>(a2)));
      break;

    case __NR_mincore: {
      if (!trap_from_el0(tf) || Process::current == nullptr ||
          (a0 & (PAGE_SIZE - 1u)) != 0) {
        result = -DAVEOS_EINVAL;
        break;
      }
      uintptr_t va = static_cast<uintptr_t>(a0);
      uintptr_t vec = static_cast<uintptr_t>(a2);
      size_t pages = static_cast<size_t>(a1) / PAGE_SIZE +
                     ((a1 & (PAGE_SIZE - 1u)) != 0 ? 1 : 0);
      uint8_t chunk[256];
      result = 0;
      while (pages > 0 && result == 0) {
        size_t n = pages < sizeof(chunk) ? pages : sizeof(chunk);
        for (size_t i = 0; i < n; i++) {
          auto in_core = Process::current->page_in_core(va + i * PAGE_SIZE);
          if (!in_core) {
            result = -DAVEOS_ENOMEM;
            break;
          }
          chunk[i] = *in_core;
        }
        if (result == 0 && !UAccess::copyout(vec, chunk, n)) {
          result = -DAVEOS_EFAULT;
        }
        va += n * PAGE_SIZE;
        vec += n;
        pages -= n;
      }
      break;
    }

    case __NR_msync:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(
          Process::current->msync(static_cast<uintptr_t>(a0),
                                  static_cast<size_t>(a1),
                                  static_cast<int>(a2)));
      break;

    case DAVEOS_SYS_THREAD_EXIT:
      tf->x[0] = static_cast<uint64_t>(a0);
      if (trap_from_el0(tf) && Process::current != nullptr) {
        Ptrace::before_thread_exit(static_cast<int>(a0));
        Process::thread_exit(static_cast<int>(a0));
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      if (scheduler.current != nullptr) {
        scheduler.current->state = THREAD_UNUSED;
      }
      return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));

    case __NR_exit:
    case __NR_exit_group:
      tf->x[0] = static_cast<uint64_t>(a0);
      if (trap_from_el0(tf) && Process::current != nullptr) {
        Ptrace::before_thread_exit(static_cast<int>(a0));
        /* Linux exit ends only a clone(CLONE_THREAD) thread; exit_group ends all. */
        if (number == __NR_exit && scheduler.current != nullptr &&
            (scheduler.current->uflags & THREAD_UF_CLONE) != 0) {
          Process::thread_exit(static_cast<int>(a0));
        } else {
          Process::current->exit_with(static_cast<int>(a0));
        }
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      if (scheduler.current != nullptr) {
        scheduler.current->state = THREAD_UNUSED;
      }
      return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));

    case DAVEOS_SYS_TZDB_VERSION:
    case DAVEOS_SYS_TZDB_GENERATION:
    case DAVEOS_SYS_TZDB_RELOAD:
    case DAVEOS_SYS_TZDB_CURRENT_ZONE:
    case DAVEOS_SYS_TZDB_ZONE_COUNT:
    case DAVEOS_SYS_TZDB_ZONE_NAME:
    case DAVEOS_SYS_TZDB_LOCATE_ZONE:
    case DAVEOS_SYS_TZDB_SYS_INFO:
    case DAVEOS_SYS_TZDB_LOCAL_INFO:
    case DAVEOS_SYS_TZDB_LEAP_COUNT:
    case DAVEOS_SYS_TZDB_LEAP_INFO:
      result = tzdb_syscall(number, a0, a1, a2, a3);
      break;

    case __NR_getrandom: {
      /* getrandom(buf, buflen, flags). Never blocks: the generator is always
       * seeded, so GRND_NONBLOCK has no effect. Short reads are allowed. */
      constexpr uint64_t kGRND_NONBLOCK = 1;
      constexpr uint64_t kGRND_RANDOM = 2;
      constexpr uint64_t kGRND_INSECURE = 4;
      constexpr size_t kGETRANDOM_MAX = 33554431u;
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      if ((a2 & ~(kGRND_NONBLOCK | kGRND_RANDOM | kGRND_INSECURE)) != 0 ||
          ((a2 & kGRND_RANDOM) != 0 && (a2 & kGRND_INSECURE) != 0)) {
        result = -DAVEOS_EINVAL;
        break;
      }
      uintptr_t buf = static_cast<uintptr_t>(a0);
      size_t len = static_cast<size_t>(a1);
      if (len > kGETRANDOM_MAX) {
        len = kGETRANDOM_MAX;
      }
      uint8_t chunk[256];
      size_t done = 0;
      while (done < len) {
        size_t n = len - done < sizeof(chunk) ? len - done : sizeof(chunk);
        Random::fill(chunk, n);
        if (!UAccess::copyout(buf + done, chunk, n)) {
          result = -DAVEOS_EFAULT;
          break;
        }
        done += n;
      }
      if (result == -DAVEOS_EFAULT) {
        break;
      }
      result = static_cast<int64_t>(done);
      break;
    }

    case __NR_statx:
      result = sys_statx(tf, a0, a1, a2, a4);
      break;

    case __NR_newfstatat:
      result = sys_newfstatat(tf, a0, a1, a2, a3);
      break;

    case __NR_fstat:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::current->fds.fstatus(
          static_cast<int>(a0), static_cast<uintptr_t>(a1),
          /*linux_stat=*/true));
      break;

    case __NR_faccessat:
    case __NR_faccessat2:
      result = sys_faccessat(tf, a0, a1, a2, a3);
      break;

    case __NR_fchmod:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::current->fds.fchmod(
          static_cast<int>(a0), static_cast<uint32_t>(a1)));
      break;

    case __NR_fchown:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(Process::current->fds.fchown(
          static_cast<int>(a0), static_cast<uint32_t>(a1),
          static_cast<uint32_t>(a2)));
      break;

    case __NR_fchdir:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = kstatus_to_errno(
          Process::current->fds.fchdir(static_cast<int>(a0)));
      break;

    case __NR_chroot:
      result = sys_chroot(tf, a0);
      break;

    case __NR_utimensat:
      result = sys_utimensat(tf, a0, a1, a2, a3);
      break;

    case __NR_getsid:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::getsid(static_cast<uint32_t>(a0));
      break;

    case __NR_getrusage:
      result = sys_getrusage(tf, static_cast<int>(a0),
                             static_cast<uintptr_t>(a1));
      break;

    case __NR_sethostname:
      result = sys_sethostname(tf, static_cast<uintptr_t>(a0),
                               static_cast<uint64_t>(a1));
      break;

    case __NR_getresuid: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      uint32_t ids[3] = {Process::current->uid(), Process::current->euid(),
                         Process::current->suid()};
      for (auto& id : ids) id = Ns::map_uid_out(Process::current, id);
      if (!UAccess::copyout(static_cast<uintptr_t>(a0), &ids[0], 4) ||
          !UAccess::copyout(static_cast<uintptr_t>(a1), &ids[1], 4) ||
          !UAccess::copyout(static_cast<uintptr_t>(a2), &ids[2], 4)) {
        result = -DAVEOS_EFAULT;
        break;
      }
      result = 0;
      break;
    }

    case __NR_getresgid: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      uint32_t ids[3] = {Process::current->gid(), Process::current->egid(),
                         Process::current->sgid()};
      for (auto& id : ids) id = Ns::map_gid_out(Process::current, id);
      if (!UAccess::copyout(static_cast<uintptr_t>(a0), &ids[0], 4) ||
          !UAccess::copyout(static_cast<uintptr_t>(a1), &ids[1], 4) ||
          !UAccess::copyout(static_cast<uintptr_t>(a2), &ids[2], 4)) {
        result = -DAVEOS_EFAULT;
        break;
      }
      result = 0;
      break;
    }

    default:
      printf("syscall: unsupported %lu\n", number);
      result = -DAVEOS_ENOSYS;
      break;
  }

  /* Out of frames: free some now, where this thread holds nothing. A failed
   * call that had no effect runs once more from its SVC. */
  bool rerun = false;
  if (Thread* t = scheduler.current; trap_from_el0(tf) && t != nullptr) {
    if (t->mem_short != 0 && Process::current != nullptr) {
      t->mem_short = 0;
      const bool retry = !filtered && result < 0 && result != -DAVEOS_EINTR &&
                         t->mem_no_retry == 0 && !mem_rerun &&
                         oom_retryable(number);
      if (retry) {
        rerun = oom_killer.relieve("syscall", /*failed=*/true);
      } else if (pmm.user_short()) {
        oom_killer.request("syscall");
      }
    }
    t->mem_retried = rerun ? 1 : 0;
  }

  bool kick_eintr = false;
  if (scheduler.current != nullptr) {
    IrqSave lock;
    kick_eintr = scheduler.current->kick_eintr != 0;
    scheduler.current->kick_eintr = 0;
  }
  const bool can_restart = !filtered && (result == -DAVEOS_EINTR) && !kick_eintr &&
                           restartable_syscall(number, a1);

  /*
   * Write the syscall result before delivery so a caught signal's SigFrame
   * snapshots the post-syscall register state (e.g. kill's 0, or -EINTR).
   */
  tf->x[0] = static_cast<uint64_t>(result);
  if (rerun) {
    tf->x[0] = orig_x0;
    tf->elr -= 4;
  }

  /* Stop before signal delivery so the tracer sees the syscall result and
   * the return PC, then the signal runs after it continues. */
  if (trace_exit) {
    Ptrace::syscall_exit();
  }

  if (trap_from_el0(tf)) {
    if (UThread::exit_if_requested()) {
      return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
    }
    SigDeliver d = Process::deliver_signals(tf, can_restart, orig_x0);
    if (d == SigDeliver::Exited) {
      return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
    }
    if (d == SigDeliver::Stopped) {
      if (can_restart && tf->elr >= 4) {
        tf->x[0] = orig_x0;
        tf->elr -= 4;
      }
      return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
    }
    if (d == SigDeliver::Handled) {
      return reinterpret_cast<uint64_t>(tf);
    }
    if (can_restart && tf->elr >= 4) {
      /* Interrupted by a stop/continue cycle with no handler (ERESTARTSYS). */
      tf->x[0] = orig_x0;
      tf->elr -= 4;
    }
  }

  return reinterpret_cast<uint64_t>(tf);
}

}  // namespace

extern "C" uint64_t exception_sync_entry(uint64_t esr, uint64_t sp) {
  TrapFrame* tf = reinterpret_cast<TrapFrame*>(sp);
  if (uint64_t resume = cpu_pan_probe_resume(tf->elr); resume != 0) {
    tf->elr = resume;
    return reinterpret_cast<uint64_t>(tf);
  }
  const SyncTrap cls = sync_trap_class(esr);
  bool from_el0 = trap_from_el0(tf) != 0;
  Thread* self = scheduler.current;
  if (from_el0) {
    kernel_lock.acquire();
  }
  /* Exit defers a kernel-stack free until this CPU has left that stack.
   * The next trap runs on the incoming stack, so the free is safe here. */
  sched_drain_deferred_kstacks();

  uint64_t ret = sp;
  if (from_el0 && UThread::exit_if_requested()) {
    ret = scheduler.block_switch(sp);
  } else if (from_el0 && cls == SyncTrap::Svc && Process::current != nullptr &&
             Process::current->state == PROC_STOPPED) {
    /* A remote stop cannot park a thread still running on this CPU.
     * Nothing has dispatched yet: resume at SVC with all arguments intact,
     * or EL0 would see the original x0 as the result of a skipped call. */
    tf->elr -= 4;
    if (Process::current->ptrace_stop_) {
      self->ptrace_hold_ = 1;
    }
    self->state = THREAD_WAITING;
    ret = scheduler.block_switch(sp);
  } else if (cls == SyncTrap::Svc) {
    /* SVC: ELR already points past the instruction. */
    ret = syscall_dispatch(tf);
  } else if (cls == SyncTrap::SoftStep && trap_from_el0(tf) &&
             Process::current != nullptr) {
    Ptrace::on_soft_step(tf);
    if (self->ptrace_frozen || (Process::current != nullptr &&
                               Process::current->state == PROC_STOPPED)) {
      ret = scheduler.block_switch(sp);
    } else {
      ret = reinterpret_cast<uint64_t>(tf);
    }
  } else if (cls == SyncTrap::Brk && trap_from_el0(tf) &&
             Process::current != nullptr) {
    Ptrace::on_breakpoint(tf);
    if (self->ptrace_frozen || (Process::current != nullptr &&
                               Process::current->state == PROC_STOPPED)) {
      ret = scheduler.block_switch(sp);
    } else {
      ret = fault_kill_user(tf, esr);
    }
  } else if (cls == SyncTrap::PageFault && trap_from_el0(tf) &&
             Process::current != nullptr) {
    uint64_t fault_t0 = timer.count();
    uintptr_t far = static_cast<uintptr_t>(cpu_get_fault_va());
    /*
     * File-backed faults can sleep in virtio_blk. The waiter resumes with
     * the Process* captured here, but Process::current is whatever
     * apply_aspace left behind — null if the process started exiting while
     * this thread was parked. Reloading current for note_onfault_lock then
     * panics in the kernel.
     */
    Process* proc = Process::current;
    self->mem_short = 0;
    VmmFault fr = proc->handle_user_fault(far, esr);
    if (UThread::exit_if_requested()) {
      ret = scheduler.block_switch(sp);
    } else {
      if (Process::current != proc && proc->state == PROC_LIVE &&
          proc->as.root != nullptr) {
        Process::current = proc;
        proc->as.activate();
      }
      if (Process::current == nullptr || proc->state != PROC_LIVE) {
        ret = scheduler.block_switch(sp);
      } else {
        if (fr == VmmFault::Handled) {
          uintptr_t page = far & ~(PAGE_SIZE - 1u);
          if (auto st = proc->note_onfault_lock(page); !st) {
            fr = VmmFault::Fatal;
          }
        }
        if (fr == VmmFault::Oom) {
          /* Sleeps until a victim's frames are back, then the instruction
           * faults again. A shortage that outlasts that kills this process.
           * Init is never killed; it keeps trying. */
          const bool again = oom_killer.relieve("page fault", self->mem_short != 0);
          self->mem_short = 0;
          constexpr uint16_t kMaxFaults = 200;
          if (UThread::exit_if_requested()) {
            ret = scheduler.block_switch(sp);
          } else if (proc->state != PROC_LIVE || proc->as.root == nullptr) {
            ret = scheduler.block_switch(sp);
          } else if (proc->id <= 1 || (again && ++self->mem_faults < kMaxFaults)) {
            ret = reinterpret_cast<uint64_t>(tf);
          } else {
            printf("oom: Killed process %u (%s): page fault found no memory\n",
                   static_cast<unsigned>(proc->id), proc->name);
            proc->exit_with_signal(DAVEOS_SIGKILL);
            ret = scheduler.block_switch(sp);
          }
        } else if (fr == VmmFault::Handled) {
          self->mem_faults = 0;
          if (self->mem_short != 0 && pmm.user_short()) {
            oom_killer.request("page fault"); /* used the reserve; refill it */
          }
          ret = reinterpret_cast<uint64_t>(tf);
        } else {
          ret = fault_kill_user(tf, esr);
        }
      }
    }
    KProf::add_fault_ns(timer.cnt_to_ns(timer.count() - fault_t0));
  } else if (trap_from_el0(tf) && Process::current != nullptr) {
    /* Other EL0 sync exceptions (brk, alignment, undefined) kill the
     * process. They must not halt the kernel. */
    ret = fault_kill_user(tf, esr);
  } else if (trap_from_el0(tf)) {
    /* User abort after the process is already gone (exit unmapped the
     * address space, then this thread returned to EL0). Switch away
     * instead of treating the fetch fault as a kernel crash. */
    ret = scheduler.block_switch(sp);
  } else {
    fault_report_kernel(tf, esr, cpu_get_fault_va());
    uart.puts("halting\n");
    for (;;) {
      cpu_wait_for_interrupt();
    }
  }

  /* A switch already handed the lock to the incoming thread. The same
   * thread returning to EL0 checks for deferred preemption before dropping
   * the entry hold, including after a block that later resumed here. */
  if (from_el0 && scheduler.current == self) {
    if (trap_from_el0(reinterpret_cast<TrapFrame*>(ret)) != 0) {
      ret = scheduler.preempt_el0_exit(ret);
    }
    if (scheduler.current == self) {
      kernel_lock.release();
    }
  }
  return ret;
}
