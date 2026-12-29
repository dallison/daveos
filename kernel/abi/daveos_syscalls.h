#pragma once

#include <stdint.h>

/*
 * DaveOS native SVC ABI (Linux aarch64 convention):
 *   number in x8, args in x0–x5, return in x0, entered via svc #0.
 *
 * Linux-shaped calls use the aarch64 __NR_* values from
 * davecc/linux/aarch64/syscall_numbers.h. DaveOS-only / guest-shaped
 * extensions live in the private band below (still passed in x8).
 */
#define DAVEOS_SYS_BASE 0x1000

/* DaveOS-only / guest-shaped private numbers. */
#define DAVEOS_SYS_SENDFD (DAVEOS_SYS_BASE + 0)
#define DAVEOS_SYS_RECVFD (DAVEOS_SYS_BASE + 1)
#define DAVEOS_SYS_GETPROCS (DAVEOS_SYS_BASE + 2)
#define DAVEOS_SYS_GETMOUNTS (DAVEOS_SYS_BASE + 3)
#define DAVEOS_SYS_GETMEMINFO (DAVEOS_SYS_BASE + 4)
#define DAVEOS_SYS_SYSLIMIT (DAVEOS_SYS_BASE + 5)
#define DAVEOS_SYS_DLOPEN (DAVEOS_SYS_BASE + 6)
#define DAVEOS_SYS_DLSYM (DAVEOS_SYS_BASE + 7)
/* DLCLOSE x1 is this struct, or 0 to finish an unload that already reported
 * fini addresses. A last reference with x1 non-zero fills the struct and
 * returns 1; the caller runs the array in reverse, then DT_FINI, then calls
 * again with x1 = 0. Layout matches daveos_dlclose_info in libc. */
#define DAVEOS_SYS_DLCLOSE (DAVEOS_SYS_BASE + 8)

struct DaveOsDlcloseInfo {
  uint64_t fini;
  uint64_t fini_array;
  uint64_t fini_count;
};
#define DAVEOS_SYS_NETIF (DAVEOS_SYS_BASE + 9)
#define DAVEOS_SYS_PING (DAVEOS_SYS_BASE + 10)
#define DAVEOS_SYS_NETSTAT (DAVEOS_SYS_BASE + 11)
#define DAVEOS_SYS_SUBSPACE_OPEN (DAVEOS_SYS_BASE + 12)
#define DAVEOS_SYS_SUBSPACE_CALL (DAVEOS_SYS_BASE + 13)
#define DAVEOS_SYS_SUBSPACE_CLOSE (DAVEOS_SYS_BASE + 14)
/* Classic select bitmap ABI (not pselect6). */
#define DAVEOS_SYS_SELECT (DAVEOS_SYS_BASE + 15)
/* Guest wire-format FS helpers (not Linux struct stat). */
#define DAVEOS_SYS_FS_STATUS (DAVEOS_SYS_BASE + 16)
#define DAVEOS_SYS_FS_DESCRIPTOR_STATUS (DAVEOS_SYS_BASE + 17)
#define DAVEOS_SYS_FS_OPEN_DIRECTORY (DAVEOS_SYS_BASE + 18)
#define DAVEOS_SYS_FS_READ_DIRECTORY (DAVEOS_SYS_BASE + 19)
#define DAVEOS_SYS_FS_CLOSE_DIRECTORY (DAVEOS_SYS_BASE + 20)
#define DAVEOS_SYS_FS_CANONICAL (DAVEOS_SYS_BASE + 21)
#define DAVEOS_SYS_FS_SET_MODIFICATION_TIME (DAVEOS_SYS_BASE + 22)
#define DAVEOS_SYS_SHM_OPEN (DAVEOS_SYS_BASE + 23)
#define DAVEOS_SYS_SHM_UNLINK (DAVEOS_SYS_BASE + 24)
/* Guest thread / sync / heap (not Linux clone/futex).
 * THREAD_CREATE: x0 fn, x1 arg, x2 tls_init, x3 tls_fini, x4 attr or 0.
 * A null attr keeps the original defaults (256 KiB stack, no guard, joinable).
 * Callers must pass 0 explicitly; a stale x4 is not a null attr. */
#define DAVEOS_SYS_THREAD_CREATE (DAVEOS_SYS_BASE + 25)
#define DAVEOS_THREAD_DETACHED 1u
/* Usable stack must be at least this. Matches libc PTHREAD_STACK_MIN. */
#define DAVEOS_THREAD_STACK_MIN (16u * 1024u)

struct DaveOsThreadCreate {
  uint64_t stack_base; /* 0: kernel allocates. Non-zero: caller owns the memory. */
  uint64_t stack_size; /* usable bytes. 0 with a null base selects 256 KiB. */
  uint64_t guard_size; /* PROT_NONE bytes below a kernel stack. Ignored if the
                        * caller supplied the stack. */
  uint32_t flags;      /* DAVEOS_THREAD_DETACHED */
  uint32_t reserved;   /* must be 0 */
};
#define DAVEOS_SYS_THREAD_JOIN (DAVEOS_SYS_BASE + 26)
#define DAVEOS_SYS_THREAD_DETACH (DAVEOS_SYS_BASE + 27)
#define DAVEOS_SYS_THREAD_EXIT (DAVEOS_SYS_BASE + 28)
#define DAVEOS_SYS_THREAD_SELF (DAVEOS_SYS_BASE + 29)
#define DAVEOS_SYS_THREAD_SLEEP (DAVEOS_SYS_BASE + 30)
#define DAVEOS_SYS_HEAP_LOCK (DAVEOS_SYS_BASE + 31)
#define DAVEOS_SYS_HEAP_UNLOCK (DAVEOS_SYS_BASE + 32)
#define DAVEOS_SYS_ADDR_WAIT (DAVEOS_SYS_BASE + 33)
#define DAVEOS_SYS_ADDR_WAKE (DAVEOS_SYS_BASE + 34)
#define DAVEOS_SYS_HARDWARE_CONCURRENCY (DAVEOS_SYS_BASE + 35)
#define DAVEOS_SYS_GET_TP (DAVEOS_SYS_BASE + 36)
#define DAVEOS_SYS_MONOTONIC_TIME (DAVEOS_SYS_BASE + 37)
#define DAVEOS_SYS_REALTIME_TIME (DAVEOS_SYS_BASE + 38)
/* DaveOS statfs wire struct (not Linux struct statfs). */
#define DAVEOS_SYS_STATFS (DAVEOS_SYS_BASE + 39)
/* TZDB stubs (libc falls back to UTC). */
#define DAVEOS_SYS_TZDB_VERSION (DAVEOS_SYS_BASE + 40)
#define DAVEOS_SYS_TZDB_GENERATION (DAVEOS_SYS_BASE + 41)
#define DAVEOS_SYS_TZDB_RELOAD (DAVEOS_SYS_BASE + 42)
#define DAVEOS_SYS_TZDB_CURRENT_ZONE (DAVEOS_SYS_BASE + 43)
#define DAVEOS_SYS_TZDB_ZONE_COUNT (DAVEOS_SYS_BASE + 44)
#define DAVEOS_SYS_TZDB_ZONE_NAME (DAVEOS_SYS_BASE + 45)
#define DAVEOS_SYS_TZDB_LOCATE_ZONE (DAVEOS_SYS_BASE + 46)
#define DAVEOS_SYS_TZDB_SYS_INFO (DAVEOS_SYS_BASE + 47)
#define DAVEOS_SYS_TZDB_LOCAL_INFO (DAVEOS_SYS_BASE + 48)
#define DAVEOS_SYS_TZDB_LEAP_COUNT (DAVEOS_SYS_BASE + 49)
#define DAVEOS_SYS_TZDB_LEAP_INFO (DAVEOS_SYS_BASE + 50)
#define DAVEOS_SYS_GETHOSTNAME (DAVEOS_SYS_BASE + 51)
#define DAVEOS_SYS_SETEUID (DAVEOS_SYS_BASE + 52)
#define DAVEOS_SYS_SETEGID (DAVEOS_SYS_BASE + 53)
/* Set the calling thread's TPIDR_EL0 (x0 = TP), the process's static TLS
 * span (x1 = bytes after the TCB for main + DSOs; new threads are sized to
 * at least this) and the user address of that span's initial image (x2,
 * laid out from TP+16; 0 for none). New threads start from the image. Used
 * by ld-daveos. */
#define DAVEOS_SYS_SET_TP (DAVEOS_SYS_BASE + 54)
/* x0 = user pointer to 16 network-order address bytes, x1 = timeout ms. */
#define DAVEOS_SYS_PING6 (DAVEOS_SYS_BASE + 55)
/* Same op values as DAVEOS_SYS_NETIF. Address and gateway are network order. */
#define DAVEOS_SYS_NETIF6 (DAVEOS_SYS_BASE + 56)
/* x0 = user pointer to DaveOsAioReq. Queues a positioned read or write. */
#define DAVEOS_SYS_AIO (DAVEOS_SYS_BASE + 57)
/* x0 = tid in this process. Wake that thread if it is blocked in a wait
 * (addr wait, join, or another cancellable sleep) so it can notice a
 * userspace cancellation flag. A thread that is not waiting is unchanged. */
#define DAVEOS_SYS_THREAD_KICK (DAVEOS_SYS_BASE + 58)
/* x0 = path, x1 = bias, x2 = map_start, x3 = map_end. Used by ld-daveos to
 * publish userland-mapped DT_NEEDED DSOs onto the kernel link map so
 * dlsym(RTLD_DEFAULT, ...) and subsequent dlopen()s see them. */
#define DAVEOS_SYS_DLREGISTER (DAVEOS_SYS_BASE + 59)
/* x0 = pipe write fd, x1 = buffer size (0 = default), x2 = uint64_t* capacity
 * out or 0. Returns the user address of a reliable subspace slot. EAGAIN when
 * no slot is free and the fd is O_NONBLOCK; otherwise polls until one is. */
#define DAVEOS_SYS_PIPE_BUF (DAVEOS_SYS_BASE + 60)
/* x0 = pipe fd, x1 = buffer, x2 = capacity. Copies the NUL-terminated
 * subspace channel name and returns its length, excluding the NUL.
 * ENOTSUP when the pipe is a plain ring. */
#define DAVEOS_SYS_PIPE_CHAN (DAVEOS_SYS_BASE + 61)
/* x0 = pipe fd (either end). Returns a new read fd with its own cursor on
 * that subspace pipe, so read() receives every later write. ENOTSUP for a
 * ring. dup of either read fd still shares one cursor. */
#define DAVEOS_SYS_PIPE_READER (DAVEOS_SYS_BASE + 62)
/* x0 = pipe read fd, x1 = pointer to a 24-byte struct:
 *   uint64 data, uint64 len, uint64 ordinal.
 * Returns the message length, 0 at EOF, or -errno. |data| is the pipe slot
 * itself. It stays valid until the next pipe_msg or read on this fd, or
 * until close. The kernel holds the subspace message for that long.
 * ENOTSUP for a ring. */
#define DAVEOS_SYS_PIPE_MSG (DAVEOS_SYS_BASE + 63)
/* x0 = pidfd, x1 = int* fds, x2 = count, x3 = flags (must be 0).
 * Each entry is a descriptor in the target process. On success those slots
 * are overwritten with close-on-exec dups in the caller. On failure the
 * array is unchanged and no new descriptor is kept. Returns 0 or -errno. */
#define DAVEOS_SYS_PIDFD_GETFDS (DAVEOS_SYS_BASE + 64)
/* x0 = pipe or unix-socket fd, x1 = DaveOsPipeGeom*, x2 = 0 query, 1 set.
 * Set rebuilds that subspace channel: the publisher is removed and created
 * again with the new slot count and slot size. A socket updates both
 * directions. The struct is written back with the applied values.
 * Returns 0 or -errno. */
#define DAVEOS_SYS_PIPE_GEOMETRY (DAVEOS_SYS_BASE + 65)
/* x1 points at two int32 fields: num_slots, then slot_size. */
/* x0 = size in bytes, x1 = flags (DAVEOS_PMEM_CLOEXEC). Returns an fd
 * for a physically contiguous pinned buffer, or -errno. Close frees the
 * buffer once the last mapping and fd reference are gone. */
#define DAVEOS_SYS_PMEM_CREATE (DAVEOS_SYS_BASE + 66)
/* x0 = pmem fd, x1 = DaveOsPmemInfo*. Fills phys/size/flags. */
#define DAVEOS_SYS_PMEM_INFO (DAVEOS_SYS_BASE + 67)
/* x0 = pmem fd, x1 = op (CLEAN/INVAL/FLUSH), x2 = offset, x3 = length.
 * Cache maintenance for DMA coherence. */
#define DAVEOS_SYS_PMEM_SYNC (DAVEOS_SYS_BASE + 68)
/* x0 = ssid user pointer, x1 = psk user pointer. Join WPA2-PSK on wlan0. */
#define DAVEOS_SYS_WLAN_JOIN (DAVEOS_SYS_BASE + 69)
/* x0 = link-map index, x1 = DaveOsDlPhdr*. Returns 1 when an object was
 * written, 0 when index is past the last object, or -errno. */
#define DAVEOS_SYS_DL_ITERATE (DAVEOS_SYS_BASE + 72)
/* x0 = sibling tid, x1 = DaveOsThreadCreate*. The returned stack
 * interval is usable memory only; the guard lies below it. */
#define DAVEOS_SYS_THREAD_GETATTR (DAVEOS_SYS_BASE + 73)

#ifndef DAVEOS_DL_PHDR_STRUCT
#define DAVEOS_DL_PHDR_STRUCT
struct DaveOsDlPhdr {
  unsigned long long load_bias;
  unsigned long long map_start;
  unsigned long long map_end;
  char name[64];
};
#endif

#ifndef DAVEOS_PMEM_INFO_STRUCT
#define DAVEOS_PMEM_INFO_STRUCT
struct DaveOsPmemInfo {
  unsigned long long phys;
  unsigned long long size;
  unsigned long long flags;
};
#endif

#ifndef DAVEOS_PMEM_CLOEXEC
#define DAVEOS_PMEM_CLOEXEC 0x80000u
#endif
#ifndef DAVEOS_PMEM_SYNC_CLEAN
#define DAVEOS_PMEM_SYNC_CLEAN 1
#endif
#ifndef DAVEOS_PMEM_SYNC_INVAL
#define DAVEOS_PMEM_SYNC_INVAL 2
#endif
#ifndef DAVEOS_PMEM_SYNC_FLUSH
#define DAVEOS_PMEM_SYNC_FLUSH 3
#endif

/* AT_FDCWD for *at syscalls (Linux). */
#define DAVEOS_AT_FDCWD (-100)

/* mlockall(2) flags — Linux values. */
#define DAVEOS_MCL_CURRENT 1
#define DAVEOS_MCL_FUTURE 2
#define DAVEOS_MCL_ONFAULT 4

/* reboot(2) magic / commands — Linux values. */
#define DAVEOS_LINUX_REBOOT_MAGIC1 0xfee1dead
#define DAVEOS_LINUX_REBOOT_MAGIC2 672274793
#define DAVEOS_LINUX_REBOOT_CMD_RESTART 0x01234567
#define DAVEOS_LINUX_REBOOT_CMD_HALT 0xcdef0123
#define DAVEOS_LINUX_REBOOT_CMD_POWER_OFF 0x4321fedc

/* DAVEOS_SYS_NETIF op. */
#define DAVEOS_NETIF_GET 0
#define DAVEOS_NETIF_SET 1
/* x1 = array of DaveOsIfList, x2 = capacity. Returns the interface count. */
#define DAVEOS_NETIF_LIST 2

/* Host-endian IPv4 fields; name is NUL-terminated. */
struct DaveOsNetIf {
  char name[16];
  uint32_t addr;
  uint32_t netmask;
  uint32_t gateway;
  uint32_t flags; /* IFF_* values from net/if.h */
};

/* One interface for DAVEOS_NETIF_LIST. index is 1-based. addr is host-endian
 * IPv4. addr6 is network order. v6_on is 1 when addr6 is configured.
 * flags uses the IFF_* values from net/if.h. */
struct DaveOsIfList {
  char name[16];
  int32_t index;
  uint32_t flags;
  uint32_t addr;
  uint32_t netmask;
  uint8_t addr6[16];
  uint32_t prefix6;
  uint32_t v6_on;
};

/* DAVEOS_SYS_AIO. state/error/result are user addresses of the aiocb words.
 * writing is the opcode: 0 read, 1 write, 2 fsync, 3 fdatasync.
 * reqprio is aio_reqprio; a lower value is served first. */
struct DaveOsAioReq {
  int32_t fd;
  int32_t writing;
  uint64_t buf;
  uint64_t len;
  uint64_t off;
  uint64_t state;
  uint64_t error;
  uint64_t result;
  int32_t reqprio;
  int32_t pad;
};

/* Network-order IPv6. prefix_len is in bits. flags bit0 = configured. */
struct DaveOsNetIf6 {
  char name[16];
  uint8_t addr[16];
  uint8_t gateway[16];
  uint32_t prefix_len;
  uint32_t flags;
};

/* One AF_INET socket row for DAVEOS_SYS_NETSTAT (host-endian addrs/ports). */
#define DAVEOS_NETSTAT_TCP 6
#define DAVEOS_NETSTAT_UDP 17
/* TCP state matches TcpSock::State. UDP: 0=bound, 1=connected. */
struct DaveOsSockInfo {
  uint32_t proto;
  uint32_t state;
  uint32_t local_addr;
  uint32_t remote_addr;
  uint16_t local_port;
  uint16_t remote_port;
};

/* TTY ioctls (Linux aarch64 / asm-generic values). */
#define DAVEOS_TIOCSCTTY 0x540E
#define DAVEOS_TIOCGPGRP 0x540F
#define DAVEOS_TIOCSPGRP 0x5410
#define DAVEOS_TIOCGWINSZ 0x5413
#define DAVEOS_TIOCGSID 0x5429
#define DAVEOS_FIONREAD 0x541B
#define DAVEOS_FIONBIO 0x5421
/* Block-device ioctls (Linux aarch64 values). */
#define DAVEOS_BLKRRPART 0x125fu
#define DAVEOS_BLKFLSBUF 0x1261u
#define DAVEOS_BLKSSZGET 0x1268u
#define DAVEOS_BLKGETSIZE64 0x80081272u
/* Loop-device ioctls (Linux numbers). SET_FD takes a backing file fd. */
#define DAVEOS_LOOP_SET_FD 0x4C00u
#define DAVEOS_LOOP_CLR_FD 0x4C01u
#define DAVEOS_LOOP_SET_PATH 0x4C10u /* arg: user path of the backing file */
#define DAVEOS_LOOP_GET_PATH 0x4C11u /* arg: user buffer, 64 bytes */
#define DAVEOS_TIOCSWINSZ 0x5414
/* Master fd: nonzero claims keyboard job-control (SIGINT/SIGQUIT/SIGTSTP
 * from the USB keyboard, without waiting for the window manager). Zero
 * releases the claim when this pair still holds it. */
#define DAVEOS_TIOCFOCUS 0x5422
/* termios ioctls (Linux request numbers). struct DaveOsTermios is the libc
 * struct termios on DaveOS: four flag words, c_line, then 32 control
 * characters. */
#define DAVEOS_TCGETS 0x5401
#define DAVEOS_TCSETS 0x5402
#define DAVEOS_TCSETSW 0x5403
#define DAVEOS_TCSETSF 0x5404
#define DAVEOS_TCSBRK 0x5409
#define DAVEOS_TCXONC 0x540A
#define DAVEOS_TCFLSH 0x540B
/* pty master only: slave index (TIOCGPTN) and slave lock (TIOCSPTLCK). */
#define DAVEOS_TIOCGPTN 0x80045430UL
#define DAVEOS_TIOCSPTLCK 0x40045431UL

#ifndef DAVEOS_TERMIOS_STRUCT
#define DAVEOS_TERMIOS_STRUCT
struct DaveOsTermios {
  uint32_t c_iflag;
  uint32_t c_oflag;
  uint32_t c_cflag;
  uint32_t c_lflag;
  uint8_t c_line;
  uint8_t c_cc[32];
  uint32_t c_ispeed;
  uint32_t c_ospeed;
};
#endif

/* mount(2) flags (Linux values). */
#define DAVEOS_MS_BIND 4096

/* DAVEOS_SYS_SYSLIMIT which values. */
#define DAVEOS_LIMIT_PID_MAX 1
#define DAVEOS_LIMIT_THREADS_MAX 2
#define DAVEOS_LIMIT_NR_OPEN 3
/* Absolute ceilings (cannot raise soft system limits above these). */
#define DAVEOS_PID_CAP 4194304
#define DAVEOS_THREADS_CAP 4194304
/* threads_max uses the larger of its boot floor and RAM / (8 * kstack). */
#define DAVEOS_PID_MAX_DEFAULT 32768
#ifndef DAVEOS_THREADS_MAX_DEFAULT
#define DAVEOS_THREADS_MAX_DEFAULT 16384 /* floor for the RAM-derived default */
#endif
/* Per-process RLIMIT_NOFILE. Soft stays 1024. The boot hard limit and
 * nr_open stay 65536. nr_open can be raised as far as NR_OPEN_MAX. */
#define DAVEOS_NOFILE_SOFT_DEFAULT 1024
#define DAVEOS_NR_OPEN_DEFAULT 65536
#define DAVEOS_NR_OPEN_MAX 1048576

/*
 * Guest errno values. These match Linux AArch64 / glibc so prebuilt
 * binaries and DaveCC libc share one ABI. Returned negated in x0.
 */
#define DAVEOS_EPERM 1
#define DAVEOS_ENOENT 2
#define DAVEOS_ESRCH 3
#define DAVEOS_EINTR 4
#define DAVEOS_EIO 5
#define DAVEOS_ENXIO 6
#define DAVEOS_E2BIG 7
#define DAVEOS_EBADF 9
#define DAVEOS_EAGAIN 11
#define DAVEOS_ENOMEM 12
#define DAVEOS_EACCES 13
#define DAVEOS_EFAULT 14
#define DAVEOS_EBUSY 16
#define DAVEOS_EEXIST 17
#define DAVEOS_EXDEV 18
#define DAVEOS_ENODEV 19
#define DAVEOS_ENOTDIR 20
#define DAVEOS_EISDIR 21
#define DAVEOS_EINVAL 22
#define DAVEOS_ENOTTY 25
#define DAVEOS_EFBIG 27
#define DAVEOS_ENOSPC 28
#define DAVEOS_ESPIPE 29
#define DAVEOS_EPIPE 32
#define DAVEOS_ERANGE 34
#define DAVEOS_EDEADLK 35
#define DAVEOS_ENOSYS 38
#define DAVEOS_ELOOP 40
#define DAVEOS_ENOMSG 42
#define DAVEOS_EIDRM 43
#define DAVEOS_EBADFD 77
#define DAVEOS_EMSGSIZE 90
#define DAVEOS_ENOTSUP 95
#define DAVEOS_ECONNRESET 104
#define DAVEOS_ETIMEDOUT 110
#define DAVEOS_ECONNREFUSED 111
#define DAVEOS_EHOSTDOWN 112
#define DAVEOS_EINPROGRESS 115

/* Linux sched_getattr/sched_setattr: v0 ends just before sched_util_min. */
#define DAVEOS_SCHED_ATTR_SIZE_VER0 48u
#define DAVEOS_SCHED_FLAG_RESET_ON_FORK 1ull
#define DAVEOS_SCHED_FLAG_KEEP_POLICY 0x08ull
#define DAVEOS_SCHED_FLAG_KEEP_PARAMS 0x10ull
struct DaveOsSchedAttr {
  uint32_t size;
  uint32_t sched_policy;
  uint64_t sched_flags;
  int32_t sched_nice;
  uint32_t sched_priority;
  uint64_t sched_runtime;
  uint64_t sched_deadline;
  uint64_t sched_period;
  uint32_t sched_util_min;
  uint32_t sched_util_max;
};

/* RLIMIT_* ids match DaveCC <sys/resource.h> / Linux. */
#define DAVEOS_RLIMIT_CPU 0
#define DAVEOS_RLIMIT_FSIZE 1
#define DAVEOS_RLIMIT_DATA 2
#define DAVEOS_RLIMIT_STACK 3
#define DAVEOS_RLIMIT_CORE 4
#define DAVEOS_RLIMIT_AS 5
#define DAVEOS_RLIMIT_MEMLOCK 6
#define DAVEOS_RLIMIT_NPROC 7
#define DAVEOS_RLIMIT_NOFILE 8
#define DAVEOS_RLIMIT_SIGPENDING 9
#define DAVEOS_RLIMIT_NLIMITS 10
#define DAVEOS_RLIM_INFINITY (~(unsigned long long)0)
/* Per-process POSIX timer id ceiling (timers also charge RLIMIT_SIGPENDING). */
#define DAVEOS_POSIX_TIMER_MAX 32767

/* Layout matches libc struct rlimit (two unsigned long on aarch64). */
struct DaveOsRlimit {
  unsigned long long soft;
  unsigned long long hard;
};

/* Physical memory snapshot for sysconf(_SC_PHYS_PAGES / _SC_AVPHYS_PAGES). */
struct DaveOsMemInfo {
  unsigned long long page_size;
  unsigned long long total_pages;
  unsigned long long free_pages;
};

/* One process-table row for DAVEOS_SYS_GETPROCS. */
struct DaveOsProcInfo {
  uint32_t pid;
  uint32_t ppid;
  uint32_t state; /* 0=live, 1=zombie, 2=stopped */
  char name[16];
};

/* One mount-table row for DAVEOS_SYS_GETMOUNTS. */
struct DaveOsMountInfo {
  char source[64];
  char target[64];
  char fstype[16];
};

/* Filesystem capacity for DAVEOS_SYS_STATFS (host-endian). */
struct DaveOsStatFs {
  uint64_t bsize;  /* fundamental block size in bytes */
  uint64_t blocks; /* total data blocks in filesystem */
  uint64_t bfree;  /* free blocks */
  uint64_t bavail; /* free blocks for unprivileged callers */
  uint64_t files;  /* total file nodes */
  uint64_t ffree;  /* free file nodes */
  char fstype[16];
};

/*
 * Register ABI summary (number in x8):
 *   openat:  x0=dirfd (AT_FDCWD), x1=path, x2=flags, x3=mode
 *   close/read/write/lseek/dup/dup3/pipe2/fcntl: Linux shapes
 *   clone: x0=flags, x1=child_stack, x2=&parent_tid, x3=tls, x4=&child_tid
 *          CLONE_PIDFD=0x1000 writes pidfd to *parent_tid
 *   wait4: x0=pid, x1=status*, x2=options, x3=rusage* (ignored)
 *   rt_sigreturn: no args (139)
 *   Private-band DaveOS calls: see DAVEOS_SYS_* above
 */

/* PROT_* / MAP_* match Linux/DaveCC <sys/mman.h>. */
#define DAVEOS_PROT_READ 0x1
#define DAVEOS_PROT_WRITE 0x2
#define DAVEOS_PROT_EXEC 0x4
#define DAVEOS_MAP_SHARED 0x01
#define DAVEOS_MAP_PRIVATE 0x02
#define DAVEOS_MAP_FIXED 0x10
#define DAVEOS_MAP_ANONYMOUS 0x20
#define DAVEOS_MAP_NORESERVE 0x4000 /* Linux: no swap reservation */
#define DAVEOS_MAP_POPULATE 0x8000  /* Linux: fault the pages in now */
#define DAVEOS_MAP_FIXED_NOREPLACE 0x100000 /* Linux value */
/* msync(2) flags — Linux values. */
#define DAVEOS_MS_ASYNC 1
#define DAVEOS_MS_INVALIDATE 2
#define DAVEOS_MS_SYNC 4
/* posix_madvise(3) / madvise(2) advice. Same values as Linux. */
#define DAVEOS_MADV_NORMAL 0
#define DAVEOS_MADV_RANDOM 1
#define DAVEOS_MADV_SEQUENTIAL 2
#define DAVEOS_MADV_WILLNEED 3
#define DAVEOS_MADV_DONTNEED 4
/* Linux futex(2) op and command values (aarch64). */
#define DAVEOS_FUTEX_WAIT 0
#define DAVEOS_FUTEX_WAKE 1
#define DAVEOS_FUTEX_WAIT_BITSET 9
#define DAVEOS_FUTEX_WAKE_BITSET 10
#define DAVEOS_FUTEX_PRIVATE 128
#define DAVEOS_FUTEX_CLOCK_REALTIME 256
#define DAVEOS_FUTEX_CMD_MASK 0x7f
/* Linux clone(2)/clone3 flag bits (aarch64). CLONE_PIDFD is in pidfd.h. */
#define DAVEOS_CLONE_VM 0x100
#define DAVEOS_CLONE_FS 0x200
#define DAVEOS_CLONE_FILES 0x400
#define DAVEOS_CLONE_SIGHAND 0x800
#define DAVEOS_CLONE_VFORK 0x4000
#define DAVEOS_CLONE_THREAD 0x10000
#define DAVEOS_CLONE_SYSVSEM 0x40000
#define DAVEOS_CLONE_SETTLS 0x80000
#define DAVEOS_CLONE_PARENT_SETTID 0x100000
#define DAVEOS_CLONE_CHILD_CLEARTID 0x200000
#define DAVEOS_CLONE_CHILD_SETTID 0x1000000
#define DAVEOS_CLONE_INTO_CGROUP 0x200000000ULL
