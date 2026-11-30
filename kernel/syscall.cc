#include "svc.h"

#include "cpu.h"
#include "daveos_syscalls.h"

#include <new>
#include "el0.h"
#include "ipv4.h"
#include "kmod.h"
#include "tcp.h"
#include "udp.h"
#include "kresult.h"
#include "pmm.h"
#include "process.h"
#include "signal.h"
#include "subspace/server.h"
#include "subspace/server_wire.h"
#include "timer.h"
#include "uaccess.h"
#include "uart.h"
#include "vfs.h"
#include "virtio_console.h"
#include "vmm.h"

#include <davecc_guest_syscalls.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string_view>
#include <time.h>
#include <vector>

/* SPSR_EL1 bit 7 = IRQ masked. */
#define SPSR_I (UINT64_C(1) << 7)

/* ESR_EL1.EC (AArch64). */
#define ESR_EC_SVC64 0x15u
#define ESR_EC_IABT_LOWER 0x20u /* instruction abort from lower EL */
#define ESR_EC_DABT_LOWER 0x24u /* data abort from lower EL */

namespace {

int is_el0_page_fault(unsigned ec) {
  return ec == ESR_EC_IABT_LOWER || ec == ESR_EC_DABT_LOWER;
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

KResult<int64_t> sys_lseek(TrapFrame* tf, int64_t fd, int64_t offset,
                           int whence) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return Process::current->fds.lseek(static_cast<int>(fd), offset, whence);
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

KResult<int> sys_open(TrapFrame* tf, uintptr_t path_uaddr, int flags) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr_t<int>(KError::Fault);
  }
  return Process::current->fds.open(path, flags);
}

KStatus sys_close(TrapFrame* tf, int64_t fd) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.close(static_cast<int>(fd));
}

KStatus sys_ftruncate(TrapFrame* tf, int64_t fd, uintptr_t len_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  int64_t length = 0;
  if (!UAccess::copyin(&length, len_uaddr, sizeof(length))) {
    return kerr(KError::Fault);
  }
  return Process::current->fds.ftruncate(static_cast<int>(fd), length);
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
  (void)mode;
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
  return Process::current->fds.open(path, flags);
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
  return Process::current->fds.unlink(path);
}

KStatus sys_mkdir(TrapFrame* tf, uintptr_t path_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr(KError::Fault);
  }
  return Process::current->fds.mkdir(path);
}

KStatus sys_unlink(TrapFrame* tf, uintptr_t path_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr(KError::Fault);
  }
  return Process::current->fds.unlink(path);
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
  return vfs.sys_mount(source, target, type_sv, flags, data,
                       Process::current->fds.cwd());
}

KStatus sys_umount(TrapFrame* tf, uintptr_t target_uaddr, int flags) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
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

KStatus sys_closedir(TrapFrame* tf, int64_t fd) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.closedir(static_cast<int>(fd));
}

KStatus sys_rename(TrapFrame* tf, uintptr_t from_uaddr, uintptr_t to_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  char from[VFS_NAME_MAX];
  char to[VFS_NAME_MAX];
  if (!UAccess::copyinstr(from, from_uaddr, sizeof(from)) ||
      !UAccess::copyinstr(to, to_uaddr, sizeof(to))) {
    return kerr(KError::Fault);
  }
  return Process::current->fds.rename(from, to);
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

KStatus sys_symlink(TrapFrame* tf, uintptr_t target_uaddr,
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
  return Process::current->fds.symlink(target, link);
}

KResult<int64_t> sys_readlink(TrapFrame* tf, uintptr_t path_uaddr,
                              uintptr_t buf_uaddr, uint64_t buflen) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return Process::current->fds.readlink(path, buf_uaddr,
                                        static_cast<size_t>(buflen));
}

KStatus sys_hardlink(TrapFrame* tf, uintptr_t target_uaddr,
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
  return Process::current->fds.hardlink(target, link);
}

KStatus sys_chmod(TrapFrame* tf, uintptr_t path_uaddr, uint32_t mode,
                  int follow) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  char path[VFS_NAME_MAX];
  if (!UAccess::copyinstr(path, path_uaddr, sizeof(path))) {
    return kerr(KError::Fault);
  }
  return Process::current->fds.chmod(path, mode, follow != 0);
}

/* uid/gid of 0xffffffff leave that field unchanged (POSIX chown -1). */
KStatus sys_chown(TrapFrame* tf, uintptr_t path_uaddr, uint32_t uid,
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
  return Process::current->fds.chown(path, uid, gid, follow != 0);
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

KStatus sys_pipe(TrapFrame* tf, uintptr_t fds_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr || fds_uaddr == 0) {
    return kerr(KError::Inval);
  }
  return Process::current->fds.pipe(fds_uaddr);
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

struct GuestSockoptArgs {
  int32_t fd;
  int32_t level;
  int32_t name;
  int32_t pad;
  uint64_t value;
  uint64_t length;
};

KStatus sys_setsockopt(TrapFrame* tf, uintptr_t args_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  GuestSockoptArgs args{};
  if (!UAccess::copyin(&args, args_uaddr, sizeof(args))) {
    return kerr(KError::Fault);
  }
  return Process::current->fds.setsockopt(
      args.fd, args.level, args.name, static_cast<uintptr_t>(args.value),
      static_cast<uint32_t>(args.length));
}

KStatus sys_getsockopt(TrapFrame* tf, uintptr_t args_uaddr) {
  if (!trap_from_el0(tf) || Process::current == nullptr) {
    return kerr(KError::Inval);
  }
  GuestSockoptArgs args{};
  if (!UAccess::copyin(&args, args_uaddr, sizeof(args))) {
    return kerr(KError::Fault);
  }
  return Process::current->fds.getsockopt(
      args.fd, args.level, args.name, static_cast<uintptr_t>(args.value),
      static_cast<uintptr_t>(args.length));
}

/* Guest ABI: write current time in microseconds to *out_addr. */
int64_t sys_time_us(TrapFrame* tf, uintptr_t out_addr, bool realtime) {
  uint64_t ns = realtime ? timer.realtime_ns() : timer.monotonic_ns();
  int64_t value = static_cast<int64_t>(ns / 1000ull);

  if (!trap_from_el0(tf)) {
    if (out_addr == 0) {
      return -1;
    }
    *reinterpret_cast<int64_t*>(out_addr) = value;
    return 0;
  }
  if (!UAccess::copyout(out_addr, &value, sizeof(value))) {
    return -1;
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
  if (clockid == 0) { /* CLOCK_REALTIME */
    ns = timer.realtime_ns();
  } else if (clockid == 1) { /* CLOCK_MONOTONIC */
    ns = timer.monotonic_ns();
  } else {
    return kerr(KError::Inval);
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
  if (clockid != 0 && clockid != 1) {
    return kerr(KError::Inval);
  }
  if (res_uaddr == 0) {
    return kok();
  }
  uint64_t freq = timer.freq();
  if (freq == 0) {
    freq = 1;
  }
  uint64_t res_ns = 1000000000ull / freq;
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

/* UP: cpu=0, node=0. */
KStatus sys_getcpu(TrapFrame* tf, uintptr_t cpu_uaddr, uintptr_t node_uaddr,
                   uintptr_t /*cache*/) {
  unsigned zero = 0;
  if (cpu_uaddr != 0) {
    if (!trap_from_el0(tf)) {
      *reinterpret_cast<unsigned*>(cpu_uaddr) = zero;
    } else if (!UAccess::copyout(cpu_uaddr, &zero, sizeof(zero))) {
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

constexpr size_t kSubspaceWireMax = 16384;

KResult<int64_t> install_subspace_fds(std::vector<KRefPtr<File>>* files,
                                      uintptr_t fds_uaddr, size_t fds_cap) {
  if (Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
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

uint64_t syscall_dispatch(TrapFrame* tf) {
  /*
   * Publish the live trap frame before any IoBlock path so wakers'
   * set_result(thread, …) hits this SVC's registers (accept/connect).
   */
  if (scheduler.current != nullptr) {
    scheduler.current->sp = tf;
  }

  uint64_t number = tf->x[16];
  int64_t a0 = static_cast<int64_t>(tf->x[0]);
  int64_t a1 = static_cast<int64_t>(tf->x[1]);
  int64_t a2 = static_cast<int64_t>(tf->x[2]);
  int64_t a3 = static_cast<int64_t>(tf->x[3]);
  int64_t a4 = static_cast<int64_t>(tf->x[4]);
  int64_t a5 = static_cast<int64_t>(tf->x[5]);
  int64_t result = 0;

  switch (number) {
    case DAVE_SYS_WRITE: {
      auto r = sys_write(tf, a0, static_cast<uintptr_t>(a1),
                         static_cast<uint64_t>(a2));
      if (kis_block(r)) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      result = kresult_to_errno(r);
      break;
    }

    case DAVE_SYS_READ: {
      auto r = sys_read(tf, a0, static_cast<uintptr_t>(a1),
                        static_cast<uint64_t>(a2));
      if (kis_block(r)) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      result = kresult_to_errno(r);
      break;
    }

    case DAVE_SYS_LSEEK:
      result = kresult_to_errno(sys_lseek(tf, a0, static_cast<int64_t>(a1),
                                          static_cast<int>(a2)));
      break;

    case DAVE_SYS_OPEN:
      result = kresult_to_errno(
          sys_open(tf, static_cast<uintptr_t>(a0), static_cast<int>(a1)));
      (void)a2; /* mode ignored */
      break;

    case DAVE_SYS_CLOSE:
      result = kstatus_to_errno(sys_close(tf, a0));
      break;

    case DAVE_SYS_FTRUNCATE:
      result = kstatus_to_errno(
          sys_ftruncate(tf, a0, static_cast<uintptr_t>(a1)));
      break;

    case DAVE_SYS_SHM_OPEN:
      result = kresult_to_errno(
          sys_shm_open(tf, static_cast<uintptr_t>(a0), static_cast<int>(a1),
                       static_cast<int>(a2)));
      break;

    case DAVE_SYS_SHM_UNLINK:
      result = kstatus_to_errno(
          sys_shm_unlink(tf, static_cast<uintptr_t>(a0)));
      break;

    case DAVE_SYS_FS_CREATE_DIRECTORY:
      result = kstatus_to_errno(sys_mkdir(tf, static_cast<uintptr_t>(a0)));
      (void)a1; /* mode ignored */
      break;

    case DAVE_SYS_UNLINK:
    case DAVE_SYS_FS_REMOVE:
      result = kstatus_to_errno(sys_unlink(tf, static_cast<uintptr_t>(a0)));
      break;

    case DAVE_SYS_FS_SET_CURRENT_PATH:
      result = kstatus_to_errno(sys_chdir(tf, static_cast<uintptr_t>(a0)));
      break;

    case DAVE_SYS_FS_CURRENT_PATH:
      result = kstatus_to_errno(
          sys_getcwd(tf, static_cast<uintptr_t>(a0), static_cast<uint64_t>(a1)));
      break;

    case DAVE_SYS_FS_CANONICAL:
      result = kstatus_to_errno(sys_realpath(
          tf, static_cast<uintptr_t>(a0), static_cast<uintptr_t>(a1),
          static_cast<uint64_t>(a2)));
      break;

    case DAVE_SYS_FS_OPEN_DIRECTORY:
      result = kresult_to_errno(sys_opendir(tf, static_cast<uintptr_t>(a0)));
      break;

    case DAVE_SYS_FS_READ_DIRECTORY:
      result = kresult_to_errno(
          sys_readdir(tf, a0, static_cast<uintptr_t>(a1)));
      break;

    case DAVE_SYS_FS_CLOSE_DIRECTORY:
      result = kstatus_to_errno(sys_closedir(tf, a0));
      break;

    case DAVE_SYS_FS_RENAME:
      result = kstatus_to_errno(sys_rename(tf, static_cast<uintptr_t>(a0),
                                           static_cast<uintptr_t>(a1)));
      break;

    case DAVE_SYS_FS_STATUS:
      result = kstatus_to_errno(
          sys_fs_status(tf, static_cast<uintptr_t>(a0), static_cast<int>(a1),
                        static_cast<uintptr_t>(a2)));
      break;

    case DAVE_SYS_FS_DESCRIPTOR_STATUS:
      result = kstatus_to_errno(
          sys_fs_descriptor_status(tf, a0, static_cast<uintptr_t>(a1)));
      break;

    case DAVE_SYS_FS_CREATE_SYMLINK:
      result = kstatus_to_errno(sys_symlink(tf, static_cast<uintptr_t>(a0),
                                            static_cast<uintptr_t>(a1)));
      break;

    case DAVE_SYS_FS_READ_SYMLINK:
      result = kresult_to_errno(
          sys_readlink(tf, static_cast<uintptr_t>(a0),
                       static_cast<uintptr_t>(a1), static_cast<uint64_t>(a2)));
      break;

    case DAVE_SYS_FS_CREATE_HARD_LINK:
      result = kstatus_to_errno(sys_hardlink(tf, static_cast<uintptr_t>(a0),
                                             static_cast<uintptr_t>(a1)));
      break;

    case DAVE_SYS_FS_SET_PERMISSIONS:
      result = kstatus_to_errno(
          sys_chmod(tf, static_cast<uintptr_t>(a0), static_cast<uint32_t>(a1),
                    static_cast<int>(a2)));
      break;

    case DAVE_SYS_FS_SET_MODIFICATION_TIME:
      result = kstatus_to_errno(
          sys_set_mtime(tf, static_cast<uintptr_t>(a0),
                        static_cast<uintptr_t>(a1)));
      break;

    case DAVE_SYS_PIPE:
      result = kstatus_to_errno(sys_pipe(tf, static_cast<uintptr_t>(a0)));
      break;

    case DAVE_SYS_DUP:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kresult_to_errno(Process::current->fds.dup(static_cast<int>(a0)));
      break;

    case DAVE_SYS_DUP2:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kresult_to_errno(Process::current->fds.dup2(
          static_cast<int>(a0), static_cast<int>(a1)));
      break;

    case DAVE_SYS_FCNTL:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kresult_to_errno(Process::current->fds.fcntl(
          static_cast<int>(a0), static_cast<int>(a1), static_cast<int>(a2)));
      break;

    case DAVE_SYS_SOCKET:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kresult_to_errno(Process::current->fds.socket(
          static_cast<int>(a0), static_cast<int>(a1), static_cast<int>(a2)));
      break;

    case DAVE_SYS_SOCKETPAIR:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kresult_to_errno(Process::current->fds.socketpair(
          static_cast<int>(a0), static_cast<int>(a1), static_cast<int>(a2),
          static_cast<uintptr_t>(a3)));
      break;

    case DAVE_SYS_BIND:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(Process::current->fds.bind(
          static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<uint32_t>(a2)));
      break;

    case DAVE_SYS_LISTEN:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(
          Process::current->fds.listen(static_cast<int>(a0),
                                       static_cast<int>(a1)));
      break;

    case DAVE_SYS_ACCEPT: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      auto r = Process::current->fds.accept(static_cast<int>(a0),
                                            static_cast<uintptr_t>(a1),
                                            static_cast<uintptr_t>(a2));
      if (kis_block(r)) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      result = kresult_to_errno(r);
      break;
    }

    case DAVE_SYS_CONNECT: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      auto st = Process::current->fds.connect(static_cast<int>(a0),
                                              static_cast<uintptr_t>(a1),
                                              static_cast<uint32_t>(a2));
      if (kis_block(st)) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      result = kstatus_to_errno(st);
      break;
    }

    case DAVE_SYS_SEND: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      auto r = Process::current->fds.send(static_cast<int>(a0),
                                          static_cast<uintptr_t>(a1),
                                          static_cast<size_t>(a2),
                                          static_cast<int>(a3));
      if (kis_block(r)) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      result = kresult_to_errno(r);
      break;
    }

    case DAVE_SYS_RECV: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      auto r = Process::current->fds.recv(static_cast<int>(a0),
                                          static_cast<uintptr_t>(a1),
                                          static_cast<size_t>(a2),
                                          static_cast<int>(a3));
      if (kis_block(r)) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      result = kresult_to_errno(r);
      break;
    }

    case DAVE_SYS_SENDMSG: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      auto r = Process::current->fds.sendmsg(static_cast<int>(a0),
                                             static_cast<uintptr_t>(a1),
                                             static_cast<int>(a2));
      if (kis_block(r)) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      result = kresult_to_errno(r);
      break;
    }

    case DAVE_SYS_RECVMSG: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      auto r = Process::current->fds.recvmsg(static_cast<int>(a0),
                                             static_cast<uintptr_t>(a1),
                                             static_cast<int>(a2));
      if (kis_block(r)) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      result = kresult_to_errno(r);
      break;
    }

    case DAVE_SYS_SHUTDOWN:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(
          Process::current->fds.shutdown(static_cast<int>(a0),
                                         static_cast<int>(a1)));
      break;

    case DAVE_SYS_SETSOCKOPT:
      result = kstatus_to_errno(sys_setsockopt(tf, static_cast<uintptr_t>(a0)));
      break;

    case DAVE_SYS_GETSOCKOPT:
      result = kstatus_to_errno(sys_getsockopt(tf, static_cast<uintptr_t>(a0)));
      break;

    case DAVE_SYS_HEAP_LOCK:
      tf->spsr |= SPSR_I;
      result = 0;
      break;

    case DAVE_SYS_HEAP_UNLOCK:
      tf->spsr &= ~SPSR_I;
      result = 0;
      break;

    case DAVE_SYS_THREAD_YIELD: {
      /* Commit return value before delivery so a SigFrame saves x0==0. */
      tf->x[0] = 0;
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

    case DAVE_SYS_THREAD_SLEEP: {
      uint32_t ticks = sys_sleep_ticks(tf, static_cast<uintptr_t>(a0));
      (void)a1; /* remaining not filled yet */
      if (ticks == 0) {
        result = -1; /* EINVAL */
        break;
      }
      tf->x[0] = 0;
      if (trap_from_el0(tf)) {
        /* restartable: SA_RESTART rewinds to this svc after the handler. */
        SigDeliver d = Process::deliver_signals(tf, true);
        if (d == SigDeliver::Exited || d == SigDeliver::Stopped) {
          return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
        }
        if (d == SigDeliver::Handled) {
          return reinterpret_cast<uint64_t>(tf);
        }
      }
      scheduler.sleep_current(ticks);
      return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
    }

    case DAVE_SYS_THREAD_SELF:
      result = scheduler.current != nullptr && scheduler.current->tid != 0
                   ? static_cast<int64_t>(scheduler.current->tid)
                   : (scheduler.current != nullptr
                          ? static_cast<int64_t>(scheduler.current->id)
                          : 0);
      break;

    case DAVE_SYS_GET_TP:
      result = static_cast<int64_t>(cpu_get_user_tls());
      break;

    case DAVE_SYS_THREAD_CREATE: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      auto r = Process::thread_create(static_cast<uintptr_t>(a0),
                                      static_cast<uintptr_t>(a1),
                                      static_cast<uintptr_t>(a2),
                                      static_cast<uintptr_t>(a3));
      if (!r) {
        result = r.error() == KError::Nomem ? -DAVEOS_ENOMEM : -DAVEOS_EINVAL;
      } else {
        result = *r;
      }
      break;
    }

    case DAVE_SYS_THREAD_JOIN: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -DAVEOS_EINVAL;
        break;
      }
      auto st = Process::thread_join(static_cast<uint32_t>(a0),
                                     static_cast<uintptr_t>(a1));
      if (kis_block(st)) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      if (!st) {
        result = st.error() == KError::NotFound ? -DAVEOS_ESRCH : -DAVEOS_EINVAL;
      } else {
        result = 0;
      }
      break;
    }

    case DAVE_SYS_THREAD_DETACH: {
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

    case DAVE_SYS_ADDR_WAIT: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      auto r = Process::addr_wait(static_cast<uintptr_t>(a0),
                                  static_cast<uintptr_t>(a1),
                                  static_cast<size_t>(a2),
                                  static_cast<int64_t>(a3));
      if (kis_block(r)) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      if (!r) {
        result = -1;
      } else {
        result = *r;
      }
      break;
    }

    case DAVE_SYS_ADDR_WAKE: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      auto r = Process::addr_wake(static_cast<uintptr_t>(a0),
                                  static_cast<int>(a1));
      result = r ? *r : -1;
      break;
    }

    case DAVE_SYS_HARDWARE_CONCURRENCY:
      result = 1;
      break;

    case DAVE_SYS_MONOTONIC_TIME:
      result = sys_monotonic_time(tf, static_cast<uintptr_t>(a0));
      break;

    case DAVE_SYS_REALTIME_TIME:
      result = sys_realtime_time(tf, static_cast<uintptr_t>(a0));
      break;

    case DAVE_SYS_GETPID:
      result = Process::current != nullptr
                   ? static_cast<int64_t>(Process::current->id)
                   : -1;
      break;

    case DAVE_SYS_GETHOSTNAME: {
      if (!trap_from_el0(tf)) {
        result = -1;
        break;
      }
      if (a1 == 0) {
        result = -DAVEOS_EINVAL;
        break;
      }
      static constexpr char k_hostname[] = "daveos";
      size_t n = sizeof(k_hostname); /* include NUL */
      if (static_cast<uint64_t>(a1) < n) {
        n = static_cast<size_t>(a1);
      }
      if (!UAccess::copyout(static_cast<uintptr_t>(a0), k_hostname, n)) {
        result = -1;
        break;
      }
      result = 0;
      break;
    }

    case DAVE_SYS_UNAME: {
      if (!trap_from_el0(tf)) {
        result = -1;
        break;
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
      fill(u.sysname, "DaveOS");
      fill(u.nodename, "daveos");
      fill(u.release, "0.1");
      fill(u.version, "DaveOS");
      fill(u.machine, "aarch64");
      if (!UAccess::copyout(static_cast<uintptr_t>(a0), &u, sizeof(u))) {
        result = -1;
        break;
      }
      result = 0;
      break;
    }

    case DAVEOS_SYS_FORK:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kresult_to_errno(Process::fork(tf));
      break;

    case DAVEOS_SYS_WAITPID: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      auto r = Process::waitpid_el0(a0 <= 0 ? 0u : static_cast<uint32_t>(a0),
                                    static_cast<uintptr_t>(a1),
                                    static_cast<int>(a2));
      if (kis_block(r)) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      result = kresult_to_errno(r);
      break;
    }

    case DAVEOS_SYS_BRK:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kresult_to_errno(
          Process::current->brk(static_cast<uintptr_t>(a0)));
      break;

    case DAVEOS_SYS_EXEC: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      char path[VFS_NAME_MAX];
      if (!UAccess::copyinstr(path, static_cast<uintptr_t>(a0), sizeof(path))) {
        result = -1;
        break;
      }
      auto st = Process::current->exec(path, static_cast<uintptr_t>(a1),
                                       static_cast<uintptr_t>(a2), tf);
      if (st) {
        /* tf rewritten for the new image; do not clobber x0 again. */
        return reinterpret_cast<uint64_t>(tf);
      }
      result = kstatus_to_errno(st);
      break;
    }

    case DAVEOS_SYS_KILL:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      /* pid > 0: process; pid == 0: caller's pgrp; pid < 0: pgrp -pid. */
      if (static_cast<int64_t>(a0) < 0) {
        result = kstatus_to_errno(Process::kill_pgrp(
            static_cast<uint32_t>(-static_cast<int64_t>(a0)),
            static_cast<int>(a1)));
      } else if (a0 == 0) {
        result = kstatus_to_errno(Process::kill_pgrp(
            Process::current->pgid(), static_cast<int>(a1)));
      } else {
        result = kstatus_to_errno(
            Process::kill(static_cast<uint32_t>(a0), static_cast<int>(a1)));
      }
      break;

    case DAVEOS_SYS_SIGACTION:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(
          Process::sigaction(static_cast<int>(a0),
                             static_cast<uintptr_t>(a1),
                             static_cast<uintptr_t>(a2)));
      break;

    case DAVEOS_SYS_SIGRETURN: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      auto st = Process::sigreturn(tf);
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

    case DAVEOS_SYS_SIGPROCMASK:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(
          Process::sigprocmask(static_cast<int>(a0),
                               static_cast<uintptr_t>(a1),
                               static_cast<uintptr_t>(a2)));
      break;

    case DAVEOS_SYS_SIGALTSTACK:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(
          Process::sigaltstack(static_cast<uintptr_t>(a0),
                               static_cast<uintptr_t>(a1)));
      break;

    case DAVEOS_SYS_MLOCK:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(Process::current->mlock(
          static_cast<uintptr_t>(a0), static_cast<size_t>(a1)));
      break;

    case DAVEOS_SYS_MUNLOCK:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(Process::current->munlock(
          static_cast<uintptr_t>(a0), static_cast<size_t>(a1)));
      break;

    case DAVEOS_SYS_MLOCKALL:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(
          Process::current->mlockall(static_cast<int>(a0)));
      break;

    case DAVEOS_SYS_MUNLOCKALL:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(Process::current->munlockall());
      break;

    case DAVEOS_SYS_CHOWN:
      result = kstatus_to_errno(sys_chown(
          tf, static_cast<uintptr_t>(a0), static_cast<uint32_t>(a1),
          static_cast<uint32_t>(a2), static_cast<int>(a3)));
      break;

    case DAVEOS_SYS_SETPGID:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      if (a0 < 0 || a1 < 0) {
        result = -DAVEOS_EINVAL;
        break;
      }
      result = Process::setpgid(static_cast<uint32_t>(a0),
                                static_cast<uint32_t>(a1));
      break;

    case DAVEOS_SYS_GETPGID:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = Process::getpgid(static_cast<uint32_t>(a0));
      break;

    case DAVEOS_SYS_CAPGET:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = Process::cap_get(static_cast<uintptr_t>(a0),
                                static_cast<uintptr_t>(a1));
      break;

    case DAVEOS_SYS_CAPSET:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = Process::cap_set(static_cast<uintptr_t>(a0),
                                static_cast<uintptr_t>(a1));
      break;

    case DAVEOS_SYS_PRCTL:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = Process::prctl(static_cast<int>(a0), static_cast<uint64_t>(a1),
                              static_cast<uint64_t>(a2),
                              static_cast<uint64_t>(a3),
                              static_cast<uint64_t>(a4));
      break;

    case DAVEOS_SYS_SCHED_SETAFFINITY:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = Process::set_affinity(static_cast<uint32_t>(a0),
                                     static_cast<size_t>(a1),
                                     static_cast<uintptr_t>(a2));
      break;

    case DAVEOS_SYS_SCHED_GETAFFINITY:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = Process::get_affinity(static_cast<uint32_t>(a0),
                                     static_cast<size_t>(a1),
                                     static_cast<uintptr_t>(a2));
      break;

    case DAVEOS_SYS_REBOOT: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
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
      if (cmd == DAVEOS_LINUX_REBOOT_CMD_RESTART) {
        uart.puts("rebooting\n");
        cpu_reboot();
      }
      if (cmd == DAVEOS_LINUX_REBOOT_CMD_HALT ||
          cmd == DAVEOS_LINUX_REBOOT_CMD_POWER_OFF) {
        uart.puts("halting\n");
        cpu_power_off();
      }
      result = -DAVEOS_EINVAL;
      break;
    }

    case DAVEOS_SYS_EVENTFD:
      result = kresult_to_errno(
          sys_eventfd(tf, static_cast<uint64_t>(a0),
                      static_cast<uint32_t>(a1)));
      break;

    case DAVEOS_SYS_TIMERFD_CREATE:
      result = kresult_to_errno(
          sys_timerfd_create(tf, static_cast<int>(a0),
                             static_cast<uint32_t>(a1)));
      break;

    case DAVEOS_SYS_TIMERFD_SETTIME:
      result = kstatus_to_errno(
          sys_timerfd_settime(tf, static_cast<int>(a0), static_cast<int>(a1),
                              static_cast<uintptr_t>(a2),
                              static_cast<uintptr_t>(a3)));
      break;

    case DAVEOS_SYS_TIMERFD_GETTIME:
      result = kstatus_to_errno(
          sys_timerfd_gettime(tf, static_cast<int>(a0),
                              static_cast<uintptr_t>(a1)));
      break;

    case DAVEOS_SYS_POLL:
      result = kresult_to_errno(
          sys_poll(tf, static_cast<uintptr_t>(a0),
                   static_cast<unsigned>(a1), static_cast<int>(a2)));
      break;

    case DAVEOS_SYS_SELECT:
      result = kresult_to_errno(
          sys_select(tf, static_cast<int>(a0), static_cast<uintptr_t>(a1),
                     static_cast<uintptr_t>(a2), static_cast<uintptr_t>(a3),
                     static_cast<uintptr_t>(a4)));
      break;

    case DAVEOS_SYS_EPOLL_CREATE1:
      result = kresult_to_errno(
          sys_epoll_create1(tf, static_cast<uint32_t>(a0)));
      break;

    case DAVEOS_SYS_EPOLL_CTL:
      result = kstatus_to_errno(
          sys_epoll_ctl(tf, static_cast<int>(a0), static_cast<int>(a1),
                        static_cast<int>(a2), static_cast<uintptr_t>(a3)));
      break;

    case DAVEOS_SYS_EPOLL_WAIT:
      result = kresult_to_errno(
          sys_epoll_wait(tf, static_cast<int>(a0),
                         static_cast<uintptr_t>(a1), static_cast<int>(a2),
                         static_cast<int>(a3)));
      break;

    case DAVEOS_SYS_SENDFD: {
      auto st = sys_sendfd(tf, static_cast<int>(a0), static_cast<int>(a1));
      if (kis_block(st)) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      result = kstatus_to_errno(st);
      break;
    }

    case DAVEOS_SYS_RECVFD: {
      auto r = sys_recvfd(tf, static_cast<int>(a0));
      if (kis_block(r)) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      result = kresult_to_errno(r);
      break;
    }

    case DAVEOS_SYS_GETPROCS:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kresult_to_errno(Process::getprocs(
          static_cast<uintptr_t>(a0), static_cast<int>(a1)));
      break;

    case DAVEOS_SYS_MOUNT:
      result = kstatus_to_errno(sys_mount(
          tf, static_cast<uintptr_t>(a0), static_cast<uintptr_t>(a1),
          static_cast<uintptr_t>(a2), static_cast<uint64_t>(a3),
          static_cast<uintptr_t>(a4)));
      break;

    case DAVEOS_SYS_UMOUNT:
      result = kstatus_to_errno(
          sys_umount(tf, static_cast<uintptr_t>(a0), static_cast<int>(a1)));
      break;

    case DAVEOS_SYS_GETMOUNTS:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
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
      if (kis_block(r)) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      result = kresult_to_errno(r);
      break;
    }

    case DAVEOS_SYS_SUBSPACE_CALL: {
      auto r = sys_subspace_call(tf, static_cast<uintptr_t>(a0),
                                 static_cast<size_t>(a1),
                                 static_cast<uintptr_t>(a2),
                                 static_cast<size_t>(a3),
                                 static_cast<uintptr_t>(a4),
                                 static_cast<size_t>(a5));
      if (kis_block(r)) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      result = kresult_to_errno(r);
      break;
    }

    case DAVEOS_SYS_SUBSPACE_CLOSE:
      result = kstatus_to_errno(
          sys_subspace_close(tf, static_cast<int64_t>(a0)));
      break;

    case DAVEOS_SYS_PRLIMIT64:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(Process::prlimit64(
          static_cast<uint32_t>(a0), static_cast<int>(a1),
          static_cast<uintptr_t>(a2), static_cast<uintptr_t>(a3)));
      break;

    case DAVEOS_SYS_GETMEMINFO: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      DaveOsMemInfo info{};
      info.page_size = PAGE_SIZE;
      info.total_pages = pmm.total_count();
      info.free_pages = pmm.free_count();
      if (!UAccess::copyout(static_cast<uintptr_t>(a0), &info, sizeof(info))) {
        result = -1;
        break;
      }
      result = 0;
      break;
    }

    case DAVEOS_SYS_SYSLIMIT:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(Process::syslimit(
          static_cast<int>(a0), static_cast<uintptr_t>(a1),
          static_cast<uintptr_t>(a2)));
      break;

    case DAVEOS_SYS_DLOPEN:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kresult_to_errno(
          Process::dlopen(static_cast<uintptr_t>(a0), static_cast<int>(a1)));
      break;

    case DAVEOS_SYS_DLSYM:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kresult_to_errno(
          Process::dlsym(static_cast<uintptr_t>(a0),
                         static_cast<uintptr_t>(a1)));
      break;

    case DAVEOS_SYS_DLCLOSE:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(
          Process::dlclose(static_cast<uintptr_t>(a0)));
      break;

    case DAVEOS_SYS_CLOCK_GETTIME:
      result = kstatus_to_errno(sys_clock_gettime(
          tf, static_cast<int>(a0), static_cast<uintptr_t>(a1)));
      break;

    case DAVEOS_SYS_GETTIMEOFDAY:
      result = kstatus_to_errno(sys_gettimeofday(
          tf, static_cast<uintptr_t>(a0), static_cast<uintptr_t>(a1)));
      break;

    case DAVEOS_SYS_CLOCK_GETRES:
      result = kstatus_to_errno(sys_clock_getres(
          tf, static_cast<int>(a0), static_cast<uintptr_t>(a1)));
      break;

    case DAVEOS_SYS_GETCPU:
      result = kstatus_to_errno(sys_getcpu(
          tf, static_cast<uintptr_t>(a0), static_cast<uintptr_t>(a1),
          static_cast<uintptr_t>(a2)));
      break;

    case DAVEOS_SYS_SETSID:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kresult_to_errno(Process::setsid());
      break;

    case DAVEOS_SYS_GETUID:
      result = Process::current != nullptr
                   ? static_cast<int64_t>(Process::current->uid())
                   : -1;
      break;

    case DAVEOS_SYS_GETEUID:
      result = Process::current != nullptr
                   ? static_cast<int64_t>(Process::current->euid())
                   : -1;
      break;

    case DAVEOS_SYS_GETGID:
      result = Process::current != nullptr
                   ? static_cast<int64_t>(Process::current->gid())
                   : -1;
      break;

    case DAVEOS_SYS_GETEGID:
      result = Process::current != nullptr
                   ? static_cast<int64_t>(Process::current->egid())
                   : -1;
      break;

    case DAVEOS_SYS_GETGROUPS:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kresult_to_errno(
          Process::getgroups(static_cast<uintptr_t>(a1), static_cast<int>(a0)));
      break;

    case DAVEOS_SYS_SETUID:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(Process::setuid(static_cast<uint32_t>(a0)));
      break;

    case DAVEOS_SYS_SETEUID:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(Process::seteuid(static_cast<uint32_t>(a0)));
      break;

    case DAVEOS_SYS_SETGID:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(Process::setgid(static_cast<uint32_t>(a0)));
      break;

    case DAVEOS_SYS_SETEGID:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(Process::setegid(static_cast<uint32_t>(a0)));
      break;

    case DAVEOS_SYS_SETGROUPS:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(
          Process::setgroups(static_cast<int>(a0), static_cast<uintptr_t>(a1)));
      break;

    case DAVEOS_SYS_INIT_MODULE: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      char path[VFS_NAME_MAX];
      if (!UAccess::copyinstr(path, static_cast<uintptr_t>(a0), sizeof(path))) {
        result = -1;
        break;
      }
      result = kresult_to_errno(Kmod::load_path(path));
      break;
    }

    case DAVEOS_SYS_DELETE_MODULE: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      char name[64];
      if (!UAccess::copyinstr(name, static_cast<uintptr_t>(a0), sizeof(name))) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(Kmod::unload(name));
      break;
    }

    case DAVEOS_SYS_NETIF: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      int op = static_cast<int>(a0);
      DaveOsNetIf nif{};
      if (!UAccess::copyin(&nif, static_cast<uintptr_t>(a1), sizeof(nif))) {
        result = -1;
        break;
      }
      nif.name[sizeof(nif.name) - 1] = '\0';
      if (op == DAVEOS_NETIF_GET) {
        Ipv4::IfConfig cfg{};
        if (auto st = Ipv4::get_ifconfig(nif.name, &cfg); !st) {
          result = kstatus_to_errno(st);
          break;
        }
        nif.addr = cfg.addr;
        nif.netmask = cfg.netmask;
        nif.gateway = cfg.gateway;
        nif.flags = cfg.configured ? 1u : 0u;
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
        result = -1;
      }
      break;
    }

    case DAVEOS_SYS_PING: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(
          Ipv4::ping(static_cast<uint32_t>(a0), static_cast<uint32_t>(a1)));
      break;
    }

    case DAVEOS_SYS_NETSTAT: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      int max = static_cast<int>(a1);
      if (max < 0 || max > 256) {
        result = -1;
        break;
      }
      DaveOsSockInfo local[256];
      int n = 0;
      if (max > 0) {
        int nt = Tcp::snapshot(local, max);
        n = nt;
        if (n < max) {
          n += Udp::snapshot(local + n, max - n);
        }
      }
      if (n > 0 &&
          !UAccess::copyout(static_cast<uintptr_t>(a0), local,
                            static_cast<size_t>(n) * sizeof(DaveOsSockInfo))) {
        result = -1;
        break;
      }
      result = n;
      break;
    }

    case DAVEOS_SYS_CLONE: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kresult_to_errno(Process::clone(
          tf, static_cast<uint64_t>(a0), static_cast<uintptr_t>(a1),
          static_cast<uintptr_t>(a2), static_cast<uintptr_t>(a3),
          static_cast<uintptr_t>(a4)));
      break;
    }

    case DAVEOS_SYS_PIDFD_OPEN: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kresult_to_errno(
          Process::pidfd_open(a0 <= 0 ? 0u : static_cast<uint32_t>(a0),
                              static_cast<unsigned>(a1)));
      break;
    }

    case DAVEOS_SYS_PIDFD_SEND_SIGNAL: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      /* a2=siginfo*, a3=flags ignored in this subset. */
      result = kstatus_to_errno(
          Process::pidfd_send_signal(static_cast<int>(a0), static_cast<int>(a1)));
      break;
    }

    case DAVEOS_SYS_WAITID: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      auto r = Process::waitid_el0(static_cast<int>(a0),
                                   static_cast<uint32_t>(a1),
                                   static_cast<uintptr_t>(a2),
                                   static_cast<int>(a3));
      if (kis_block(r)) {
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      result = kresult_to_errno(r);
      break;
    }

    case DAVEOS_SYS_IOCTL: {
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      Process* p = Process::current;
      int fd = static_cast<int>(a0);
      unsigned long req = static_cast<unsigned long>(a1);
      File* f = p->fds.file(fd);
      if (f == nullptr) {
        result = -1;
        break;
      }
      if (req == DAVEOS_TIOCSCTTY) {
        /* Steal not supported; require session leader with no ctty. */
        Device* dev = f->device();
        if (dev == nullptr ||
            (dev->mode() & VFS_S_IFMT) != VFS_S_IFCHR ||
            p->sid() != p->id || p->ctty_rdev() != 0) {
          result = -1;
          break;
        }
        p->maybe_acquire_ctty(VFS_RDEV_CONSOLE, 0);
        result = (p->ctty_rdev() != 0) ? 0 : -1;
        break;
      }
      if (req == DAVEOS_TIOCGPGRP) {
        Device* dev = f->device();
        if (dev == nullptr || (dev->mode() & VFS_S_IFMT) != VFS_S_IFCHR) {
          result = -1;
          break;
        }
        if (p->ctty_rdev() == 0) {
          result = -1;
          break;
        }
        int32_t fg = static_cast<int32_t>(Process::tty_fg_pgid());
        if (a2 != 0 &&
            !UAccess::copyout(static_cast<uintptr_t>(a2), &fg, sizeof(fg))) {
          result = -1;
          break;
        }
        result = 0;
        break;
      }
      if (req == DAVEOS_TIOCSPGRP) {
        Device* dev = f->device();
        if (dev == nullptr || (dev->mode() & VFS_S_IFMT) != VFS_S_IFCHR) {
          result = -1;
          break;
        }
        int32_t pg = 0;
        if (a2 == 0 ||
            !UAccess::copyin(&pg, static_cast<uintptr_t>(a2), sizeof(pg)) ||
            pg <= 0) {
          result = -1;
          break;
        }
        result = kstatus_to_errno(
            Process::tty_set_fg_pgid(static_cast<uint32_t>(pg)));
        break;
      }
      if (req == DAVEOS_TIOCGWINSZ) {
        Device* dev = f->device();
        if (dev == nullptr || (dev->mode() & VFS_S_IFMT) != VFS_S_IFCHR) {
          result = -1;
          break;
        }
        if (a2 != 0) {
          uint16_t rows = 24;
          uint16_t cols = 80;
          if (VirtioConsole::ready()) {
            VirtioConsole::winsize(&rows, &cols);
          }
          struct {
            uint16_t ws_row;
            uint16_t ws_col;
            uint16_t ws_xpixel;
            uint16_t ws_ypixel;
          } ws = {rows, cols, 0, 0};
          if (!UAccess::copyout(static_cast<uintptr_t>(a2), &ws, sizeof(ws))) {
            result = -1;
            break;
          }
        }
        result = 0;
        break;
      }
      if (req == DAVEOS_TIOCSWINSZ) {
        Device* dev = f->device();
        if (dev == nullptr || (dev->mode() & VFS_S_IFMT) != VFS_S_IFCHR) {
          result = -1;
          break;
        }
        if (a2 == 0 || !VirtioConsole::ready()) {
          result = -1;
          break;
        }
        struct {
          uint16_t ws_row;
          uint16_t ws_col;
          uint16_t ws_xpixel;
          uint16_t ws_ypixel;
        } ws{};
        if (!UAccess::copyin(&ws, static_cast<uintptr_t>(a2), sizeof(ws))) {
          result = -1;
          break;
        }
        VirtioConsole::set_winsize(ws.ws_row, ws.ws_col);
        result = 0;
        break;
      }
      result = -1;
      break;
    }

    case DAVE_SYS_MMAP:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kresult_to_errno(
          Process::current->mmap(static_cast<uintptr_t>(a0),
                                 static_cast<size_t>(a1),
                                 static_cast<int>(a2),
                                 static_cast<int>(a3),
                                 static_cast<int>(a4), a5));
      break;

    case DAVE_SYS_MUNMAP:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(
          Process::current->munmap(static_cast<uintptr_t>(a0),
                                   static_cast<size_t>(a1)));
      break;

    case DAVE_SYS_MPROTECT:
      if (!trap_from_el0(tf) || Process::current == nullptr) {
        result = -1;
        break;
      }
      result = kstatus_to_errno(
          Process::current->mprotect(static_cast<uintptr_t>(a0),
                                     static_cast<size_t>(a1),
                                     static_cast<int>(a2)));
      break;

    case DAVE_SYS_THREAD_EXIT:
      tf->x[0] = static_cast<uint64_t>(a0);
      if (trap_from_el0(tf) && Process::current != nullptr) {
        Process::thread_exit(static_cast<int>(a0));
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      if (scheduler.current != nullptr) {
        scheduler.current->state = THREAD_UNUSED;
      }
      return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));

    case DAVE_SYS_ABORT:
    case DAVE_SYS_EXIT:
    case DAVE_SYS_EXIT_CLEAN:
      tf->x[0] = static_cast<uint64_t>(a0);
      if (trap_from_el0(tf) && Process::current != nullptr) {
        Process::current->exit_with(static_cast<int>(a0));
        return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
      }
      if (scheduler.current != nullptr) {
        scheduler.current->state = THREAD_UNUSED;
      }
      return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));

    case DAVE_SYS_TZDB_VERSION:
    case DAVE_SYS_TZDB_GENERATION:
    case DAVE_SYS_TZDB_RELOAD:
    case DAVE_SYS_TZDB_CURRENT_ZONE:
    case DAVE_SYS_TZDB_ZONE_COUNT:
    case DAVE_SYS_TZDB_ZONE_NAME:
    case DAVE_SYS_TZDB_LOCATE_ZONE:
    case DAVE_SYS_TZDB_SYS_INFO:
    case DAVE_SYS_TZDB_LOCAL_INFO:
    case DAVE_SYS_TZDB_LEAP_COUNT:
    case DAVE_SYS_TZDB_LEAP_INFO:
      /* Optional host tzdb query; libc falls back to UTC on -1. */
      result = -1;
      break;

    default:
      printf("syscall: unsupported %lu\n", number);
      result = -1;
      break;
  }

  /*
   * Write the syscall result before delivery so a caught signal's SigFrame
   * snapshots the post-syscall register state (e.g. kill's 0, not getpid).
   */
  tf->x[0] = static_cast<uint64_t>(result);

  if (trap_from_el0(tf)) {
    SigDeliver d = Process::deliver_signals(tf);
    if (d == SigDeliver::Exited || d == SigDeliver::Stopped) {
      return scheduler.block_switch(reinterpret_cast<uint64_t>(tf));
    }
    if (d == SigDeliver::Handled) {
      return reinterpret_cast<uint64_t>(tf);
    }
  }

  return reinterpret_cast<uint64_t>(tf);
}

}  // namespace

extern "C" uint64_t exception_sync_entry(uint64_t esr, uint64_t sp) {
  TrapFrame* tf = reinterpret_cast<TrapFrame*>(sp);
  unsigned ec = static_cast<unsigned>((esr >> 26) & 0x3fu);

  if (ec == ESR_EC_SVC64) {
    /* AArch64 SVC: ELR already prefers the instruction after svc. */
    return syscall_dispatch(tf);
  }

  if (is_el0_page_fault(ec) && trap_from_el0(tf) &&
      Process::current != nullptr) {
    uintptr_t far = static_cast<uintptr_t>(cpu_get_fault_va());
    if (Process::current->as.handle_fault(
            far, esr, Process::current->vm_policy()) == VmmFault::Handled) {
      return reinterpret_cast<uint64_t>(tf);
    }
    printf("fault: ESR=%016llx FAR=%016llx ELR=%016llx (kill proc %u)\n",
           (uint64_t)esr, (uint64_t)far, (uint64_t)tf->elr,
           (unsigned)Process::current->id);
    Process::current->exit_with(PROC_EXIT_FAULT);
    return scheduler.block_switch(sp);
  }

  printf("SYNC: ESR=%016llx FAR=%016llx ELR=%016llx\n",
         (uint64_t)esr, (uint64_t)cpu_get_fault_va(),
         (uint64_t)tf->elr);
  uart.puts("halting\n");
  for (;;) {
  }
  return sp;
}
