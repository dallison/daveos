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
    single/double-indirect, multi-block bitmap, `..` via `parent_ino`)
    on **virtio-blk** when QEMU presents one as `/`, else 1 MiB ramdisk
    as `/`; shell mounts `/dev/ramdisk`.
13. ~~**Unix-domain sockets**~~ — `AF_UNIX` `SOCK_STREAM`/`SOCK_DGRAM`
    (pathname + abstract), `socketpair`, bind/listen/accept/connect,
    byte/datagram I/O, `sendmsg`/`recvmsg` `SCM_RIGHTS`, `SO_PEERCRED`.
14. **Userland pipe sizing** — `F_SETPIPE_SZ` / sized `pipe2` (kernel
    capacity already exists).
15. **Signal polish** — `WUNTRACED`; broader `EINTR` / `SA_RESTART` on
    waitpid and pipes.
16. ~~**lseek**~~ — guest `SYS_LSEEK` / posix `lseek` on open files;
    `realpath` via `FS_CANONICAL`.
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
36. ~~vdso for getting time~~ — `linux-vdso.so.1` at `AT_SYSINFO_EHDR`,
    `__kernel_{clock_gettime,gettimeofday,clock_getres,getcpu,rt_sigreturn}`;
    CNTPCT from EL0 + seqlocked vvar; libc prefers vDSO then syscall.
37. ~~ext4 filesystem~~ — extent-based rootfs (auto-detect vs davefs),
    `tools/mkext4.py`, multi-sector virtio reads, PMM block cache; qemu_smoke
    + in-guest `/bin/davecc` on ext4.
38. ~~plugins for devices and filesystems~~ — builtin + ET_DYN .ko; FS/block/char/irq registries
39. ~~network support~~ — `NetDevice`/`NetRegistry` + `virtio_net.ko` +
    IPv4/UDP/TCP + DHCP client + route UI + broadcast TX (40, 70–74, 79, 81–82).
40. ~~IPv4~~ — ARP + ICMP echo; `ifconfig` / `ping`; QEMU SLIRP defaults
41. IPv6
42. ~~kill command~~ — `/bin/kill` (`-s`/`-SIG`/`-n`, `-l`; kernel `kill(pid,0)`)
43. ~~/lib/ld-daveos.so interpreter~~ — PT_INTERP + auxv; userland ld.so
44. ~~users and groups~~ — `/etc/{passwd,group,shadow,shells,sudoers}` +
    libc getpw*/getgr*/getspnam; user `dallison` + `/home/dallison`
45. ~~telnet server~~ — see item 74 (`telnetd`)
46. ftp server
47. ~~simple init~~ — shell-based `/bin/init` + `/etc/init.d/rcS` (temporary)
48. ~~subspace in the kernel~~ — `subspace::Server` on a dedicated kernel
    thread (co20); syscalls `SUBSPACE_OPEN/CALL/CLOSE`; userspace client
    lib + `subspace_demo` (1 publisher, 1 subscriber, SHM data plane)
49. adastra for init (replaces shell-based init)
50. ~~grep command~~ — `/bin/grep` (`-invchqF`, simple BRE / `-F`)
51. ~~background tasks in shell~~ — `&`, `jobs` / `fg` / `bg` / `wait`;
    waitpid `WNOHANG`
52. ~~posix_spawn~~ — userspace fork+file_actions+attrs+execve/p
53. ~~pidfd support~~ — `pidfd_open` / `pidfd_send_signal` / `waitid(P_PIDFD)`;
    `clone(CLONE_PIDFD)`; pollable PidFd Device
54. ~~davecc tools installed~~ — host-davecc cross-builds `/bin/davecc` (+
    daveld/archivist/elfdump/aarch64asm/*dasm), `/lib/libcdaveos.{a,so}`,
    `/usr/include`; davefs triple-indirect (~1 GiB files); EL0 ELF window
    expanded to 32 MiB below moved sigtramp/vDSO
55. std:thread support for davecc/daveos
56. SMP multi-cpu support
57. atomics for daveos
58. mlock
59. mprotect
60. ~~heap expansion~~ — userland malloc grows via `sbrk` (contiguous brk)
61. bash (no GPL)
62. top
63. ~~date command~~ — `/bin/date` (`-u`, `+FORMAT`)
64. ~~diff command~~ — `/bin/diff` (`-u`, `-q`)
65. scheduler attributes
66. /proc/sys/kernel configs
67. ~~linux like clone system call~~ — `DAVEOS_SYS_CLONE` subset (`CLONE_PIDFD`);
    full flag set still open
68. ~~nic module~~ — `virtio_net.ko` (virtio-mmio net, NetRegistry)
69. ~~inet_ptoa and inet_atop~~ — libc host-endian IPv4 helpers
70. ~~UDP over IPv4~~ — AF_INET SOCK_DGRAM (bind/sendto/recvfrom)
71. ~~TCP over IPv4~~ — AF_INET SOCK_STREAM (listen/accept/connect)
72. ~~telnetd~~ — TCP shell on :23, QEMU hostfwd :2323 (`nc localhost 2323`)
73. tty process groups — `setpgid` / `getpgid` / `tcsetpgrp` / `tcgetpgrp`;
    shell Ctrl-Z / stopped jobs (`WUNTRACED`)
74. full `clone` / `clone3` flags — `CLONE_VM`/`CLONE_FILES`/`CLONE_SIGHAND`/
    `CLONE_THREAD`/… beyond `CLONE_PIDFD`
75. `pidfd_getfd` — borrow an fd from another process via pidfd
76. ~~login / getty auth~~ — `/bin/login` + `/bin/passwd` + `/bin/sudo`;
    empty shadow = no password; setuid-on-exec for passwd/sudo
77. ~~DHCP client~~ — `/bin/dhcp` (DISCOVER/OFFER/REQUEST/ACK); rcS DHCP then
    static SLIRP fallback; kernel IPv4 broadcast TX for `0.0.0.0→255.255.255.255`
78. seed new `/bin` tools in `userimg` — `kill`/`date`/`grep`/`diff`/`udptest`/
    `tcptest`/`telnetd`/`netstat`/`dhcp`/`route` are rootfs-only today
79. ~~network polish~~ — `SO_BROADCAST`/`TCP_NODELAY` accepted; `/bin/route`
    shows connected + default gateway from `daveos_netif`
80. ~~netstat command~~ — `/bin/netstat` (`-altun`) via `DAVEOS_SYS_NETSTAT`
81. ucontext
82. openssl for ssh, etc.
83. hdmi support
84. raspberry pi board
85. uboot or other bootloader support
86. /proc/PID/task entries
87. ~~vim or equivalent~~ — `/bin/vi` (STEVIE 3.7A port, ANSI/VT100 + `:!cmd`)
88. proper bsp support
89. ~~alternative signal stacks~~ — `sigaltstack` + `SA_ONSTACK`; per-thread
    alt stack; `altstack_demo` smoke
90. ~~expand davefs to support much bigger filesystems~~ — multi-block
    free bitmap (volumes to ~2 TiB), sparse 1 GiB rootfs, free-block
    search hint, auto-scaled inode tables
91. qemu speedup (-accel hvf -cpu host)
92. **Interrupt-driven block I/O** — `VirtioBlk` busy-spins on `used.idx`
    today; park the caller (`IoBlock` / `block_switch`) and complete from
    the virtio-blk IRQ, like console RX. Same class of debt: virtio-net
    TX still spins. Needs async waiters under the sync `BlockDevice` API
    (davefs/ext4 assume in-line `read`/`write`).
93. ~~CPU / arch portability~~ — portable `cpu.h` (`user_tls` / `user_sp` /
    `fault_va`, IRQ save/restore, barriers, icache sync, idle wait);
    AArch64 impl in `arch/aarch64/` (`timer_asm.S`, `trapframe.h`);
    TrapFrame / GIC / MMU / context switch stay under `arch/`
94. ~~virtio-console~~ — builtin `VirtioConsole` (RX/TX + `F_SIZE`); QEMU
    `-device virtconsole` on stdio; `TIOCGWINSZ` + config-change `SIGWINCH`;
    `/dev/console` prefers virtio when present (PL011 early/fallback)
95. ~~fast lookup in link map for dlsym~~ — `std::unordered_map` cookie/name
    indexes on the DynLoad link map + cached DT_SYMTAB/GNU hash per object
96. ~~zygote DynLoad fork inherit~~ — `clone_link_map` copies link map +
    indexes/`dso_next` on fork (shared ELF image bytes); child `dlopen` of
    a preload is a cookie hit (no remap); `zygote_demo` smoke
97. ~~vi insert QoL~~ — BS joins previous line; insert ^W/^U, arrows/Home/End/Del;
    normal-mode `gg`
98. ~~persistent rootfs /home~~ — `mkext4.py --merge-from` updates
    `/tmp/daveos_rootfs.img` in place; `qemu_cmd` / `make run` keep `/home`
    and `etc/{passwd,group,shadow,sudoers,shells}`
99. 

