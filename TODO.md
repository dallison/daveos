# DaveOS TODO

1. ~~Configurable pipe buffers~~ (`Pipe::create(capacity)`, default 512,
   max 64K). Parked: `F_SETPIPE_SZ` / sized `pipe2` from userland.
2. ~~Irqsave critical sections~~ (`IrqSave` / `cpu_irq_save`): scheduler,
   PMM, heap, process table, pipes. Full sleeping mutexes and SMP spinlocks
   can wait until longer critical sections or a second CPU.
3. ~~Signal mask / `SA_RESTART` / stop-cont~~ (`sigprocmask`, `sa_mask`,
   `SA_RESTART` on sleep, `SIGSTOP`/`SIGCONT`). Optional follow-ups: `SA_RESTART`
   / `EINTR` for waitpid and pipes; `WUNTRACED`.
4. ~~eventfd / timerfd~~ (Linux-like create/read/write + timerfd_settime/
   gettime on the 100 Hz tick). Optional: `EFD_SEMAPHORE` stress,
   `CLOCK_REALTIME`, `TFD_TIMER_CANCEL_ON_SET`.
5. ~~C++26 contracts~~ on key kernel APIs (`pre` / `contract_assert`, UART
   violation handler). Grow coverage as new entry points land.
6. ~~poll / select / epoll~~ (level + `EPOLLET`; wait queues on
   pipe/eventfd/timerfd).
7. ~~pipe sendfd/recvfd~~ (SCM_RIGHTS-style fd passing on the pipe
   ancillary queue). Optional: unix-domain sockets if a stream+credential
   API is needed later.
8. Safe-RTOS C++26 migration (in progress):
   - Done: `KResult`, `IrqSave`, contracts, `File::OpenObject`, bounded
     `FdTable` (`inplace_vector`, `VFS_MAX_FDS`), span-based `copyinstr`,
     sleeping `Mutex` with priority inheritance (`MutexGuard`), bounded
     process table (`inplace_vector`, `PROC_MAX`, pid = slot+1).
   - Ready queues stay intrusive (RT O(1)). Keep `IrqSave` for short
     non-blocking sections (PMM/sched/heap); use `Mutex` when sleeping is OK.
   - Done also: `Pipe` / `EventFd` use per-object `Mutex` (user copy with
     IRQs enabled); `TimerFd` keeps `IrqSave` (armed list walked from tick).
   - Done also: more `pre` on Process/Vmm/ElfLoader/Mutex/TimerFd hot APIs
     (kernel invariants; user-facing bad args stay `KError`).
   - Next: optional `Mutex` on other sleepable waiters; grow contracts as
     new APIs land.
9. ~~EPOLLET + multi-waiter poll queues~~ (`PollWaitQueue` on
   pipe/eventfd/timerfd; `Scheduler::wake` early-wakes `SLEEPING`).
10. ~~Real virtual memory~~ — COW `fork`, demand-zero `brk`/anon `mmap`
    via shared zero page, EL0 fault handler; **MAP_PRIVATE file-backed
    `mmap`** (eager fill). Still open: `MAP_SHARED`, demand paging, swap.
11. ~~libcdaveos in userland~~ — `crt0` + `link_libc.ld`, C `libc_demo`
    linked with `@davecc//:libc_daveos` (write/open/read/close/mmap).
12. ~~**Filesystem**~~ — ramfs (dirs/cwd/rename/symlinks/hard links/
    `stat`/`chmod`/`utimens`) plus block-backed **davefs** (direct +
    single-indirect, `..` via `parent_ino`) on **virtio-blk** when QEMU
    presents one as `/`, else 1 MiB ramdisk as `/`; shell mounts `/dev/ramdisk`.
13. ~~**Unix-domain sockets**~~ — `AF_UNIX` `SOCK_STREAM`/`SOCK_DGRAM`
    (pathname + abstract), `socketpair`, bind/listen/accept/connect,
    byte/datagram I/O, `sendmsg`/`recvmsg` `SCM_RIGHTS`, `SO_PEERCRED`.
14. **Userland pipe sizing** — `F_SETPIPE_SZ` / sized `pipe2` (kernel
    capacity already exists).
15. **Signal polish** — `WUNTRACED`; broader `EINTR` / `SA_RESTART` on
    waitpid and pipes.
16. **lseek** — guest `SYS_LSEEK` / posix `lseek` on open files.
17. ~~**MAP_SHARED**~~ — tmpfs/`/dev/shm` shared pages + `shm_open`; still
    open: davefs `MAP_SHARED`, demand-paged file maps, `msync`.
18. ~~Configurable process/thread caps~~ — runtime `pid_max` /
    `threads_max` via `daveos_syslimit` (defaults 256, absolute cap 4096).
    Still open: truly unbounded growth / recycling beyond the cap.
19. ~~User-level threads / pthreads~~ — multiple EL0 threads per process
    (`DAVE_SYS_THREAD_CREATE/JOIN/DETACH/EXIT`, `ADDR_WAIT/WAKE`), TLS +
    trampoline, libc `thrd_*` + `pthread_create/join/detach/exit` and
    addr-wait mutex/cond. Follow-ups: items 29–32.
20. /dev; ~~/proc~~ — procfs mount with meminfo, cpuinfo, self, and
    `/proc/PID/{status,comm,fd}` (fd entries as symlinks). ~~/sys~~ —
    sysfs with `class/{net,tty}` and `block/` from device registries.
21. ~~timerfd resolution of nanoseconds~~ — CNTPCT deadlines; physical
    timer reprogrammed to the earliest armed timerfd (sub-tick wakeups).
22. dynamic context switch quantums rather than fixed
23. ~~rlimit~~ — `prlimit64` / `getrlimit` / `setrlimit`; `RLIMIT_NOFILE`
    enforced on fd alloc/`dup2`; `RLIMIT_NPROC` on `fork`. Other resources
    reported (stack/core/infinity defaults); hard ceilings match kernel
    bounds (`VFS_MAX_FDS`, `PROC_MAX`, `USER_STACK_MAX`).
24. ~~sysconf~~ — libc `sysconf` for DaveOS: `_SC_PAGESIZE` (4096),
    `_SC_CLK_TCK` (100), `_SC_OPEN_MAX`/`_SC_CHILD_MAX` via rlimits,
    `_SC_PHYS_PAGES`/`_SC_AVPHYS_PAGES` via `getmeminfo`, plus common
    option/limit queries (mapped files, shm, timers, nprocessors, …).
25. ~~Dynamic loader for exec~~ — `create_elf` / `exec` load `PT_DYNAMIC`
    mains via `DynLoad` + `DT_NEEDED` (`dyn_exec`, `libc_dyn` +
    `/lib/libcdaveos.so`). Still open: `DT_INIT` trampoline, PIE mains at
    `USER_CODE_BASE`.
26. ~~dlopen/dlsym/dlclose~~ — kernel `DynLoad` (AArch64 RELA + GNU hash),
    `DAVEOS_SYS_DLOPEN/DLSYM/DLCLOSE`, libc wrappers; `dyn_demo` +
    `/lib/libplug.so`. Still open: `dlerror` detail, fini arrays, unmap on
    `dlclose`, TEXTREL, versioned symbols.
27. ~~gettimeofday~~ — `DAVEOS_SYS_GETTIMEOFDAY` + libc; CNTPCT realtime.
28. ~~clock_gettime~~ — `DAVEOS_SYS_CLOCK_GETTIME` (REALTIME/MONOTONIC) +
    guest `DAVE_SYS_{MONOTONIC,REALTIME}_TIME` (µs) for older callers.
29. **Per-thread signal masks** — `pthread_sigmask` / per-TCB blocked set;
    delivery picks an unblocked runnable thread in the process.
30. **`pthread_kill` / `tgkill`** — queue a signal for a specific tid
    (not only process-wide `kill`).
31. **pthread attr / stack APIs** — `pthread_attr_{set,get}stack(size)`,
    detachstate, guardsize; honor attrs in `pthread_create`.
32. **pthread polish** — `pthread_once`, rwlocks, timed mutex/cond against
    realtime deadlines; cancelation is optional / later.
33. ~~rpath in DynLoad~~ — search `DT_RUNPATH` (else `DT_RPATH`, with
    `$ORIGIN`) before `/lib` and `/bin`; `dyn_exec` links with `-rpath /lib`.
34. finish run_init in dynamic linker (.so init and termination)
35. ~~uthread aarch64 trampoline/TLS out of kernel/uthread.cc~~ —
    `arch/aarch64/uthread.cc` (`map_tramp`, `alloc_tls`).
36. vdso for getting time
37. ext4 filesystem
38. ~~plugins for devices and filesystems~~ — builtin + ET_DYN .ko; FS/block/char/irq registries
39. network support — started: `NetDevice`/`NetRegistry` + loadable
    `virtio_net.ko` (QEMU virtio-net probe/RX/TX); still open: sockets,
    DHCP.
40. ~~IPv4~~ — ARP + ICMP echo; `ifconfig` / `ping`; QEMU SLIRP defaults
41. IPv6
42. TCP
44. kill command
45. ~~/lib/ld-daveos.so interpreter~~ — PT_INTERP + auxv; userland ld.so
46. ~~users and groups~~ — `/etc/{passwd,group,shadow,shells}` + libc getpw*/getgr* (no login yet)
47. telnet server
48. ftp server
49. ~~simple init~~ — shell-based `/bin/init` + `/etc/init.d/rcS` (temporary)
50. subspace in the kernel
51. adastra for init (replaces shell-based init)
52. grep command
53. background tasks in shell
54. linux style variable quanta for context switches
55. ~~posix_spawn~~ — userspace fork+file_actions+attrs+execve/p
56. pidfd support
57. davecc tools installed
58. std:thread support for davecc/daveos
59. SMP multi-cpu support
60. atomics for daveos
61. mlock
62. mprotect
63. ~~heap expansion~~ — userland malloc grows via `sbrk` (contiguous brk)
64. full hard-real-time scheduler
65. bash (no GPL)
66. top
67. date command
68. diff command
69. scheduler attributes
70. /proc/sys/kernel configs
71. linux like clone system call
72. ~~nic module~~ — `virtio_net.ko` (virtio-mmio net, NetRegistry)
73. ~~inet_ptoa and inet_atop~~ — libc host-endian IPv4 helpers
74. ~~UDP over IPv4~~ — AF_INET SOCK_DGRAM (bind/sendto/recvfrom)
75. ~~TCP over IPv4~~ — AF_INET SOCK_STREAM (listen/accept/connect)
76. ~~telnetd~~ — TCP shell on :23, QEMU hostfwd :2323 (`nc localhost 2323`)
77. 


