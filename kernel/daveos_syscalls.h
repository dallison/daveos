#pragma once

#include <stdint.h>

/*
 * DaveOS-local syscall numbers (not part of the DaveCC guest ABI).
 * User code passes these in x16 with svc #0.
 */
#define DAVEOS_SYS_FORK 200
#define DAVEOS_SYS_WAITPID 201
#define DAVEOS_SYS_BRK 202
#define DAVEOS_SYS_EXEC 203
#define DAVEOS_SYS_KILL 204
#define DAVEOS_SYS_SIGACTION 205
#define DAVEOS_SYS_SIGRETURN 206
#define DAVEOS_SYS_SIGPROCMASK 207
#define DAVEOS_SYS_EVENTFD 208
#define DAVEOS_SYS_TIMERFD_CREATE 209
#define DAVEOS_SYS_TIMERFD_SETTIME 210
#define DAVEOS_SYS_TIMERFD_GETTIME 211
#define DAVEOS_SYS_POLL 212
#define DAVEOS_SYS_SELECT 213
#define DAVEOS_SYS_EPOLL_CREATE1 214
#define DAVEOS_SYS_EPOLL_CTL 215
#define DAVEOS_SYS_EPOLL_WAIT 216
#define DAVEOS_SYS_SENDFD 217
#define DAVEOS_SYS_RECVFD 218
#define DAVEOS_SYS_GETPROCS 219
#define DAVEOS_SYS_MOUNT 220
#define DAVEOS_SYS_UMOUNT 221
#define DAVEOS_SYS_GETMOUNTS 222
#define DAVEOS_SYS_PRLIMIT64 223
#define DAVEOS_SYS_GETMEMINFO 224
#define DAVEOS_SYS_SYSLIMIT 225
#define DAVEOS_SYS_DLOPEN 226
#define DAVEOS_SYS_DLSYM 227
#define DAVEOS_SYS_DLCLOSE 228
#define DAVEOS_SYS_CLOCK_GETTIME 229
#define DAVEOS_SYS_GETTIMEOFDAY 230
#define DAVEOS_SYS_SETSID 231
#define DAVEOS_SYS_IOCTL 232
#define DAVEOS_SYS_GETUID 233
#define DAVEOS_SYS_GETEUID 234
#define DAVEOS_SYS_GETGID 235
#define DAVEOS_SYS_GETEGID 236
#define DAVEOS_SYS_GETGROUPS 237
#define DAVEOS_SYS_SETUID 238
#define DAVEOS_SYS_SETEUID 239
#define DAVEOS_SYS_SETGID 240
#define DAVEOS_SYS_SETEGID 241
#define DAVEOS_SYS_SETGROUPS 242
#define DAVEOS_SYS_INIT_MODULE 243
#define DAVEOS_SYS_DELETE_MODULE 244
#define DAVEOS_SYS_NETIF 245
#define DAVEOS_SYS_PING 246
#define DAVEOS_SYS_CLONE 247
#define DAVEOS_SYS_PIDFD_OPEN 248
#define DAVEOS_SYS_PIDFD_SEND_SIGNAL 249
#define DAVEOS_SYS_WAITID 250
#define DAVEOS_SYS_NETSTAT 251
#define DAVEOS_SYS_CLOCK_GETRES 252
#define DAVEOS_SYS_GETCPU 253
#define DAVEOS_SYS_STATFS 254
#define DAVEOS_SYS_SUBSPACE_OPEN 255
#define DAVEOS_SYS_SUBSPACE_CALL 256
#define DAVEOS_SYS_SUBSPACE_CLOSE 257
#define DAVEOS_SYS_SIGALTSTACK 258
#define DAVEOS_SYS_REBOOT 259
#define DAVEOS_SYS_MLOCK 260
#define DAVEOS_SYS_MUNLOCK 261
#define DAVEOS_SYS_MLOCKALL 262
#define DAVEOS_SYS_MUNLOCKALL 263
#define DAVEOS_SYS_CHOWN 264
#define DAVEOS_SYS_SETPGID 265
#define DAVEOS_SYS_GETPGID 266
#define DAVEOS_SYS_CAPGET 267
#define DAVEOS_SYS_CAPSET 268
#define DAVEOS_SYS_PRCTL 269
#define DAVEOS_SYS_SCHED_SETAFFINITY 270
#define DAVEOS_SYS_SCHED_GETAFFINITY 271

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

/* Host-endian IPv4 fields; name is NUL-terminated. */
struct DaveOsNetIf {
  char name[16];
  uint32_t addr;
  uint32_t netmask;
  uint32_t gateway;
  uint32_t flags; /* bit0 = configured/up */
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
#define DAVEOS_TIOCSWINSZ 0x5414

/* mount(2) flags (Linux values). */
#define DAVEOS_MS_BIND 4096

/* DAVEOS_SYS_SYSLIMIT which values. */
#define DAVEOS_LIMIT_PID_MAX 1
#define DAVEOS_LIMIT_THREADS_MAX 2
/* Absolute ceilings (cannot raise soft system limits above these). */
#define DAVEOS_PID_CAP 4096
#define DAVEOS_THREADS_CAP 4096
/* Boot defaults (overridable via SYSLIMIT). */
#define DAVEOS_PID_MAX_DEFAULT 256
#define DAVEOS_THREADS_MAX_DEFAULT 256

/*
 * Guest errno values for thread syscalls (match DaveCC libc <errno.h>
 * non-Linux / DaveOS numbering). Returned negated in x0.
 */
#define DAVEOS_ENOMEM 2
#define DAVEOS_EINVAL 7
#define DAVEOS_EAGAIN 10
#define DAVEOS_ESRCH 20
#define DAVEOS_EPERM 19
#define DAVEOS_EFAULT 37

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
#define DAVEOS_RLIMIT_NLIMITS 9
#define DAVEOS_RLIM_INFINITY (~(unsigned long long)0)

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

/* Dave guest numbers with a register ABI for asm demos:
 *   open:  x0=path, x1=flags, x2=mode (mode ignored)
 *   close: x0=fd
 *   read:  x0=fd, x1=buf, x2=len
 *   write: x0=fd, x1=buf, x2=len
 *   lseek: x0=fd, x1=offset, x2=whence (SEEK_SET/CUR/END)  (DAVE_SYS_LSEEK = 7)
 *   realpath/canonical: x0=path, x1=buf, x2=buflen  (FS_CANONICAL = 48)
 *   mkdir: x0=path, x1=mode  (DAVE_SYS_FS_CREATE_DIRECTORY = 35)
 *   unlink/remove: x0=path  (DAVE_SYS_UNLINK = 88 / FS_REMOVE = 36)
 *   chdir: x0=path  (DAVE_SYS_FS_SET_CURRENT_PATH = 39)
 *   getcwd: x0=buf, x1=buflen  (DAVE_SYS_FS_CURRENT_PATH = 38)
 *   opendir: x0=path  (DAVE_SYS_FS_OPEN_DIRECTORY = 32); returns fd
 *   readdir: x0=fd, x1=&DaveGuestDirEntry  (FS_READ_DIRECTORY = 33)
 *   closedir: x0=fd  (DAVE_SYS_FS_CLOSE_DIRECTORY = 34)
 *   rename: x0=from, x1=to  (DAVE_SYS_FS_RENAME = 37)
 *   symlink: x0=target, x1=link  (DAVE_SYS_FS_CREATE_SYMLINK = 41)
 *   hardlink: x0=target, x1=link  (DAVE_SYS_FS_CREATE_HARD_LINK = 42)
 *   readlink: x0=path, x1=buf, x2=buflen  (FS_READ_SYMLINK = 40); returns len
 *   chmod: x0=path, x1=mode, x2=follow  (FS_SET_PERMISSIONS = 43)
 *   chown: x0=path, x1=uid, x2=gid, x3=follow  (DAVEOS_SYS_CHOWN = 264);
 *          uid/gid of 0xffffffff leave that id unchanged; euid 0 required
 *   setpgid: x0=pid, x1=pgid; pid/pgid 0 mean the caller (265)
 *            returns 0 or -errno (-DAVEOS_ESRCH/-DAVEOS_EPERM/-DAVEOS_EINVAL)
 *   getpgid: x0=pid (0 = caller); returns the group id or -errno (266)
 *   capget:  x0=&{version,pid}, x1=&data[2] (nullable: version query)  (267)
 *   capset:  x0=&{version,pid}, x1=&data[2]  (268); only the caller may set
 *   prctl:   x0=option, x1..x4=args; PR_GET/SET_SECUREBITS (27/28) and
 *            PR_CAP_AMBIENT (47); returns the value or -errno  (269)
 *   sched_setaffinity: x0=pid, x1=cpusetsize, x2=&mask  (270); single CPU
 *   sched_getaffinity: x0=pid, x1=cpusetsize, x2=&mask; returns 8 (271)
 *   utimens: x0=path, x1=&int64_ns  (FS_SET_MODIFICATION_TIME = 45)
 *   stat:  x0=path, x1=follow, x2=&DaveWireStatus  (FS_STATUS = 31)
 *   fstat: x0=fd, x1=&DaveWireStatus  (FS_DESCRIPTOR_STATUS = 61)
 *   pipe:  x0=user pointer to int fds[2]  (DAVE_SYS_PIPE = 84)
 *   dup:   x0=oldfd  (DAVE_SYS_DUP = 89); returns newfd
 *   dup2:  x0=oldfd, x1=newfd  (DAVE_SYS_DUP2 = 90); returns newfd
 *   gethostname: x0=buf, x1=len  (DAVE_SYS_GETHOSTNAME = 87)
 *   uname: x0=&struct utsname  (DAVE_SYS_UNAME = 91); sysname "DaveOS"
 *   mmap:  x0=addr, x1=len, x2=prot, x3=flags, x4=fd, x5=offset
 *          (MAP_ANONYMOUS; MAP_PRIVATE file eager-fill; MAP_SHARED on
 *          tmpfs/ramfs vnodes — /dev/shm)
 *   munmap: x0=addr, x1=len
 *   ftruncate: x0=fd, x1=&int64_t length  (DAVE_SYS_FTRUNCATE = 69)
 *   shm_open: x0=name, x1=oflag, x2=mode  (DAVE_SYS_SHM_OPEN = 67)
 *             opens /dev/shm/<name>
 *   shm_unlink: x0=name  (DAVE_SYS_SHM_UNLINK = 68)
 *   brk:   x0=new_brk (0 = query); returns break or (uintptr_t)-1
 *   exec:  x0=path, x1=argv, x2=envp (NUL-terminated char* arrays; null ok)
 *   kill:  x0=pid, x1=sig  (DAVEOS_SYS_KILL = 204)
 *   sigaction: x0=sig, x1=&act, x2=&oldact (nullable)  (205)
 *   sigreturn: no args (206); restores SigFrame at SP_EL0
 *   sigprocmask: x0=how, x1=&set, x2=&oldset (nullable)  (207)
 *                set/oldset are user uint32_t bitmasks
 *   sigaltstack: x0=&stack_t (nullable), x1=&old (nullable)  (258)
 *   eventfd: x0=initval, x1=flags  (208); returns fd
 *   timerfd_create: x0=clockid, x1=flags  (209); returns fd
 *   timerfd_settime: x0=fd, x1=flags, x2=&new, x3=&old (nullable)  (210)
 *   timerfd_gettime: x0=fd, x1=&curr  (211)
 *   poll: x0=&pollfd[0], x1=nfds, x2=timeout_ms (-1 forever)  (212)
 *   select: x0=nfds, x1=&read, x2=&write, x3=&except, x4=&timeval
 *           (null sets/timeval ok; timeval null = forever)  (213)
 *   epoll_create1: x0=flags  (214); returns epfd
 *   epoll_ctl: x0=epfd, x1=op, x2=fd, x3=&epoll_event  (215)
 *   epoll_wait: x0=epfd, x1=&events, x2=maxevents, x3=timeout_ms  (216)
 *   sendfd: x0=pipe_w, x1=fd  (217); pass open-file over a pipe write end
 *   recvfd: x0=pipe_r  (218); returns new fd installed from the pipe
 *   getprocs: x0=&DaveOsProcInfo[0], x1=max; returns count  (219)
 *   mount:  x0=source, x1=target, x2=fstype (null=auto), x3=flags, x4=data
 *           (DAVEOS_SYS_MOUNT = 220); MS_BIND=4096 bind-mounts a directory;
 *           fstype tmpfs|ramfs => vnode-backed in-memory FS; data ignored
 *   umount2: x0=target, x1=flags  (DAVEOS_SYS_UMOUNT = 221); flags ignored
 *   getmounts: x0=&DaveOsMountInfo[0], x1=max; returns count  (222)
 *   prlimit64: x0=pid (0=self), x1=resource, x2=&new (nullable),
 *              x3=&old (nullable)  (DAVEOS_SYS_PRLIMIT64 = 223)
 *              RLIMIT_NOFILE soft is enforced on fd allocation; hard <= 64.
 *              RLIMIT_NPROC soft is enforced on fork; hard <= 16.
 *   getmeminfo: x0=&DaveOsMemInfo  (DAVEOS_SYS_GETMEMINFO = 224)
 *   syslimit: x0=which (PID_MAX=1, THREADS_MAX=2), x1=&new (nullable u64),
 *             x2=&old (nullable u64)  (DAVEOS_SYS_SYSLIMIT = 225)
 *             caps: PID/THREADS 4096; defaults 256. Cannot lower below live.
 *   dlopen:  x0=path, x1=flags (RTLD_NOW=2)  (DAVEOS_SYS_DLOPEN = 226)
 *            returns handle (load_bias) or -1
 *   dlsym:   x0=handle (0=RTLD_DEFAULT), x1=symbol name  (227)
 *   dlclose: x0=handle  (228)
 *   clock_gettime: x0=clockid (REALTIME=0, MONOTONIC=1), x1=&timespec  (229)
 *   gettimeofday:  x0=&timeval, x1=tz (ignored, may be null)  (230)
 *   clock_getres:  x0=clockid, x1=&timespec (nullable)  (252)
 *   getcpu:        x0=&cpu (nullable), x1=&node (nullable), x2=cache (ignored)
 *                  (253); UP returns 0/0
 *   statfs:        x0=path, x1=&DaveOsStatFs  (254)
 *   reboot: x0=magic1, x1=magic2, x2=cmd  (DAVEOS_SYS_REBOOT = 259);
 *           Linux magics; HALT/POWER_OFF → PSCI SYSTEM_OFF (exits QEMU),
 *           RESTART → PSCI SYSTEM_RESET; requires euid 0; does not return
 *   mlock: x0=addr, x1=len  (260); prefault + PTE_SOFT_LOCKED; RLIMIT_MEMLOCK
 *   munlock: x0=addr, x1=len  (261)
 *   mlockall: x0=flags (MCL_CURRENT=1, MCL_FUTURE=2, MCL_ONFAULT=4)  (262);
 *             CURRENT prefaults mapped pages + commits RLIMIT_STACK and
 *             disables further stack-grow / COW faults (RT); FUTURE locks
 *             new anon maps as populated private pages
 *   munlockall: (263); clears LOCKED + restores grow/COW
 *   clone: x0=flags, x1=child_stack, x2=&parent_tid, x3=tls, x4=&child_tid
 *          (DAVEOS_SYS_CLONE = 247); CLONE_PIDFD=0x1000 writes pidfd to
 *          *parent_tid; CSIGNAL byte accepted but ignored
 *   pidfd_open: x0=pid, x1=flags (PIDFD_NONBLOCK=0x800)  (248); returns fd
 *   pidfd_send_signal: x0=pidfd, x1=sig, x2=info (ignored), x3=flags  (249)
 *   waitid: x0=idtype (P_PID=1, P_PIDFD=3), x1=id, x2=&DaveosSiginfo,
 *           x3=options (WNOHANG|WEXITED)  (250)
 *   netstat: x0=&DaveOsSockInfo[0], x1=max (≤256); returns count  (251)
 *            TCP listen+conn then UDP bound ports; host-endian addrs/ports
 *   socket/bind/listen/accept/connect/send/recv/sendmsg/recvmsg/shutdown
 *     (DAVE_SYS_SOCKET..SHUTDOWN = 70..79): AF_UNIX STREAM/DGRAM
 *   socketpair: x0=domain, x1=type, x2=protocol, x3=&int[2]
 *     (DAVE_SYS_SOCKETPAIR = 92)
 *   setsockopt/getsockopt: x0=&{fd,level,name,pad,value,length}
 */

/* PROT_* / MAP_* match Linux/DaveCC <sys/mman.h>. */
#define DAVEOS_PROT_READ 0x1
#define DAVEOS_PROT_WRITE 0x2
#define DAVEOS_PROT_EXEC 0x4
#define DAVEOS_MAP_SHARED 0x01
#define DAVEOS_MAP_PRIVATE 0x02
#define DAVEOS_MAP_FIXED 0x10
#define DAVEOS_MAP_ANONYMOUS 0x20

