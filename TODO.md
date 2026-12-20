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
~~14. **Userland pipe sizing** — `F_SETPIPE_SZ` / sized `pipe2` (kernel
    capacity already exists).~~ — Linux `pipe2` has no size argument; capacity
    is set with `F_SETPIPE_SZ` / `F_GETPIPE_SZ` (item 168).
15. ~~**Signal polish**~~ — `WUNTRACED`; `EINTR` / `SA_RESTART` and waiter
    cancellation across blocked reads/writes, pipes, ptys, sockets, `waitpid` /
    `waitid`, `poll` / `select` / `epoll_wait`, `futex`, and `nanosleep`.
16. ~~**lseek**~~ — guest `SYS_LSEEK` / posix `lseek` on open files;
    `realpath` via `FS_CANONICAL`.
17. ~~**MAP_SHARED**~~ — tmpfs/`/dev/shm` shared pages + `shm_open`; still
    open: davefs `MAP_SHARED`, demand-paged file maps, `msync`.
18. ~~Configurable process/thread caps~~ — runtime `pid_max` /
    `threads_max` via `daveos_syslimit` (see item 248 for defaults and caps).
    Still open: truly unbounded growth / recycling beyond the cap.
19. ~~User-level threads / pthreads~~ — multiple EL0 threads per process
    (`DAVE_SYS_THREAD_CREATE/JOIN/DETACH/EXIT`, `ADDR_WAIT/WAKE`), TLS +
    trampoline, libc `thrd_*` + `pthread_create/join/detach/exit` and
    addr-wait mutex/cond. Follow-ups: items 29–32.
20. /dev; ~~/proc~~ — procfs mount with meminfo, cpuinfo, self, and
    `/proc/PID/{status,comm,fd,task}` (fd entries as symlinks;
    `task/<tid>/{status,comm}`). ~~/sys~~ — sysfs with `class/{net,tty}`
    and `block/` from device registries.
21. ~~timerfd resolution of nanoseconds~~ — CNTPCT deadlines; physical
    timer reprogrammed to the earliest armed timerfd (sub-tick wakeups).
22. ~~rlimit~~ — `prlimit64` / `getrlimit` / `setrlimit`; `RLIMIT_NOFILE`
    enforced on fd alloc/`dup2`; `RLIMIT_NPROC` on `fork`. Other resources
    reported (stack/core/infinity defaults); hard ceilings match kernel
    bounds (`VFS_MAX_FDS`, `PROC_MAX`, `USER_STACK_MAX`).
23. ~~sysconf~~ — libc `sysconf` for DaveOS: `_SC_PAGESIZE` (4096),
    `_SC_CLK_TCK` (100), `_SC_OPEN_MAX`/`_SC_CHILD_MAX` via rlimits,
    `_SC_PHYS_PAGES`/`_SC_AVPHYS_PAGES` via `getmeminfo`, plus common
    option/limit queries (mapped files, shm, timers, nprocessors, …).
24. ~~Dynamic loader for exec~~ — `create_elf` / `exec` load `PT_DYNAMIC`
    mains via `DynLoad` + `DT_NEEDED` (`dyn_exec`, `libc_dyn` +
    `/lib/libcdaveos.so`). Userland ld-daveos runs `DT_INIT`/`INIT_ARRAY`.
    Still open: kernel `run_init` trampoline.
25. ~~dlopen/dlsym/dlclose~~ — kernel `DynLoad` (AArch64 RELA + GNU hash),
    `DAVEOS_SYS_DLOPEN/DLSYM/DLCLOSE`, libc wrappers; `dyn_demo` +
    `/lib/libplug.so`. Still open: `dlerror` detail, fini arrays, unmap on
    `dlclose`, TEXTREL, versioned symbols.
26. ~~gettimeofday~~ — `DAVEOS_SYS_GETTIMEOFDAY` + libc; CNTPCT realtime.
27. ~~clock_gettime~~ — `DAVEOS_SYS_CLOCK_GETTIME` (REALTIME/MONOTONIC) +
    guest `DAVE_SYS_{MONOTONIC,REALTIME}_TIME` (µs) for older callers.
28. ~~**Per-thread signal masks**~~ — `pthread_sigmask` / per-TCB blocked set;
    delivery picks an unblocked thread in the process. See item 163.
29. ~~**`pthread_kill` / `tgkill`**~~ — queue a signal for a specific tid
    (not only process-wide `kill`). See item 161.
30. ~~**pthread attr / stack APIs**~~ — `pthread_attr_{set,get}stack(size)`,
    detachstate, guardsize; honor attrs in `pthread_create`. See item 160.
31. ~~**pthread polish**~~ — `pthread_once`, rwlocks, timed mutex/cond against
    realtime deadlines. Cancelation is still later. See items 161 and 162.
32. ~~rpath in DynLoad~~ — search `DT_RUNPATH` (else `DT_RPATH`, with
    `$ORIGIN`) before `/lib` and `/bin`; `dyn_exec` links with `-rpath /lib`.
33. finish run_init in dynamic linker (.so init and termination)
34. ~~uthread aarch64 trampoline/TLS out of kernel/sched/uthread.cc~~ —
    `arch/aarch64/uthread.cc` (`map_tramp`, `alloc_tls`).
35. ~~vdso for getting time~~ — `linux-vdso.so.1` at `AT_SYSINFO_EHDR`,
    `__kernel_{clock_gettime,gettimeofday,clock_getres,getcpu,rt_sigreturn}`;
    CNTPCT from EL0 + seqlocked vvar; libc prefers vDSO then syscall.
36. ~~ext4 filesystem~~ — extent-based rootfs (auto-detect vs davefs),
    `tools/mkext4.py`, multi-sector virtio reads, PMM block cache; qemu_smoke
    + in-guest `/bin/davecc` on ext4.
37. ~~plugins for devices and filesystems~~ — builtin + ET_DYN .ko; FS/block/char/irq registries
38. ~~network support~~ — `NetDevice`/`NetRegistry` + `virtio_net.ko` +
    IPv4/UDP/TCP + DHCP client + route UI + broadcast TX (40, 70–74, 79, 81–82).
39. ~~IPv4~~ — ARP + ICMP echo; `ifconfig` / `ping`; QEMU SLIRP defaults
40. ~~IPv6~~ — neighbor discovery, ICMPv6 echo, UDP and TCP on AF_INET6,
    loopback `::1`, link-local, a static address, and a router advertisement.
    `ping` and `ifconfig` take IPv6 text. No fragmentation and no IPv4-mapped
    sockets. See item 172.
41. ~~kill command~~ — `/bin/kill` (`-s`/`-SIG`/`-n`, `-l`; kernel `kill(pid,0)`)
42. ~~/lib/ld-daveos.so interpreter~~ — PT_INTERP + auxv; userland ld.so
43. ~~users and groups~~ — `/etc/{passwd,group,shadow,shells,sudoers}` +
    libc getpw*/getgr*/getspnam; user `dallison` + `/home/dallison`
44. ~~telnet server~~ — see item 74 (`telnetd`)
45. ~~ftp server~~
46. ~~simple init~~ — shell-based `/bin/init` + `/etc/init.d/rcS` (temporary)
47. ~~subspace in the kernel~~ — `subspace::Server` on a dedicated kernel
    thread (co20); syscalls `SUBSPACE_OPEN/CALL/CLOSE`; userspace client
    lib + `subspace_demo` (1 publisher, 1 subscriber, SHM data plane)
48. adastra for init (replaces shell-based init)
49. ~~grep command~~ — `/bin/grep` (`-invchqF`, simple BRE / `-F`)
50. ~~background tasks in shell~~ — `&`, `jobs` / `fg` / `bg` / `wait`;
    waitpid `WNOHANG`
51. ~~posix_spawn~~ — userspace fork+file_actions+attrs+execve/p
52. ~~pidfd support~~ — `pidfd_open` / `pidfd_send_signal` / `waitid(P_PIDFD)`;
    `clone(CLONE_PIDFD)`; pollable PidFd Device
53. ~~davecc tools installed~~ — host-davecc cross-builds `/bin/davecc` (+
    daveld/archivist/elfdump/aarch64asm/*dasm), `/lib/libcdaveos.{a,so}`,
    `/usr/include`; davefs triple-indirect (~1 GiB files); EL0 ELF window
    expanded to 32 MiB below moved sigtramp/vDSO
54. ~~std:thread support for davecc/daveos~~ — `std::thread` / `std::jthread` / `this_thread` run on `thrd_create`. `std::thread::hardware_concurrency` is the online CPU count. `thread_cxx` joins, moves, detaches, and stops a `jthread`.
55. ~~SMP multi-cpu support~~ — QEMU virt, up to 32 CPUs with GICv3
    (8 with GICv2). PSCI `CPU_ON`, per-CPU idle, timers and ready
    queues, and a sleepable big kernel lock so `IrqSave` stays a local mask.
    User threads run in parallel; device IRQs stay on CPU 0. `daveos.ncpu`
    and `-smp`; `make smoke` stays one CPU; `make smp` / `make smp-tcg` run
    the two-CPU demo (affinity, `getcpu`, user time on both CPUs). Still
    open: steering device IRQs off CPU 0, cpuset /
    `cpu.weight`, and a Pi enable-method.
56. atomics for daveos
57. ~~mlock~~ — `mlock`/`munlock`/`mlockall`/`munlockall`; prefault +
    `PTE_SOFT_LOCKED`; `MCL_CURRENT` commits the stack and disables further
    stack-grow / COW faults (RT path); `MCL_FUTURE` populates new anon maps.
    Still open: swap (none yet), `MCL_ONFAULT` populate-on-fault.
~~58. mprotect~~ — Real `mprotect` with `ENOMEM` on unmapped holes, WX maps,
    and commit accounting (items 178 / 181).
59. ~~heap expansion~~ — userland malloc grows via `sbrk` (contiguous brk)
60. bash (no GPL)
61. ~~top~~ — `/bin/top` (`-b`, `-n`, `-d`); interactive redraw with `q` to
    quit; CPU% from `/proc/stat` and `/proc/PID/stat` tick deltas; header
    from `/proc/{uptime,loadavg,meminfo}`. Still open: per-process memory
    columns (VIRT/RES need a per-process RSS in `/proc/PID/statm`), and the
    kernel reports idle daemons as `R`, which inflates the running-task count.
62. ~~date command~~ — `/bin/date` (`-u`, `+FORMAT`)
63. ~~diff command~~ — `/bin/diff` (`-u`, `-q`)
64. scheduler attributes
~~65. /proc/sys/kernel configs~~ — `/proc/sys/kernel/{ostype,osrelease,version,hostname,domainname,pid_max,threads-max}`. hostname and domainname are the uts store (`uname` / `gethostname`); pid_max and threads-max use the existing ceilings. `/bin/hostname NAME` writes the proc file.
66. ~~linux like clone system call~~ — `DAVEOS_SYS_CLONE` subset (`CLONE_PIDFD`);
    full flag set still open
67. ~~nic module~~ — `virtio_net.ko` (virtio-mmio net, NetRegistry)
68. ~~inet_ptoa and inet_atop~~ — libc host-endian IPv4 helpers
69. ~~UDP over IPv4~~ — AF_INET SOCK_DGRAM (bind/sendto/recvfrom)
70. ~~TCP over IPv4~~ — AF_INET SOCK_STREAM (listen/accept/connect)
71. ~~telnetd~~ — TCP shell on :23, QEMU hostfwd :2323 (`nc localhost 2323`)
72. ~~tty process groups~~ — `setpgid` / `getpgid` / `tcsetpgrp` / `tcgetpgrp`;
    shell Ctrl-Z / stopped jobs (`WUNTRACED`)
73. fuller `clone` / `clone3` still open for a shared address space (`CLONE_VFORK` / `CLONE_VM` without `CLONE_THREAD`), independent `CLONE_FILES` / `CLONE_FS` / `CLONE_SIGHAND`, namespaces, and `clone3` `set_tid`. Process clones now take a death signal and `CLONE_CHILD_SETTID` / `CLONE_CHILD_CLEARTID` (item 235).
~~74. `pidfd_getfd` — borrow an fd from another process via pidfd~~ — duplicates
    a live process's open file into the caller (`FD_CLOEXEC`); flags must be 0.
75. ~~login / getty auth~~ — `/bin/login` + `/bin/passwd` + `/bin/sudo`;
    empty shadow = no password; setuid-on-exec for passwd/sudo
76. ~~DHCP client~~ — `/bin/dhcp` (DISCOVER/OFFER/REQUEST/ACK); rcS DHCP then
    static SLIRP fallback; kernel IPv4 broadcast TX for `0.0.0.0→255.255.255.255`
77. seed new `/bin` tools in `userimg` — `kill`/`date`/`grep`/`diff`/`udptest`/
    `tcptest`/`telnetd`/`netstat`/`dhcp`/`route` are rootfs-only today
78. ~~network polish~~ — `SO_BROADCAST`/`TCP_NODELAY` accepted; `/bin/route`
    shows connected + default gateway from `daveos_netif`
79. ~~netstat command~~ — `/bin/netstat` (`-altun`) via `DAVEOS_SYS_NETSTAT`
80. ucontext
81. openssl for ssh, etc.
~~82. hdmi support~~ — On the Pi 4, `hdmi.ko` takes the firmware scanout for HDMI0 (the jack next to the USB-C port) through the VideoCore mailbox and publishes it as `/dev/fb0`. A mode change is the same mailbox. HDMI1 is unused. Flight starts `/bin/davewm` on that surface (login window, then a dave-terminal shell) and still starts getty on `/dev/console`. QEMU still loads the module only when `daveos.hdmi=1` is on the command line.
83. raspberry pi board
84. uboot or other bootloader support
85. ~~/proc/PID/task~~ entries
86. ~~vim or equivalent~~ — `/bin/vim` and `/bin/vi` (Vim 9.2, runtime in `/usr/share/vim/vim92`)
87. proper bsp support
88. ~~alternative signal stacks~~ — `sigaltstack` + `SA_ONSTACK`; per-thread
    alt stack; `altstack_demo` smoke
89. ~~expand davefs to support much bigger filesystems~~ — multi-block
    free bitmap (volumes to ~2 TiB), sparse 1 GiB rootfs, free-block
    search hint, auto-scaled inode tables
90. ~~qemu speedup (`-accel hvf -cpu host`)~~ — GICv3 + HVF on direct-kernel
    `qemu_cmd` / `start.sh` (probe via `daveos.gic=` or GICD_PIDR2). U-Boot
    path still TCG-only (HVF asserts in U-Boot). Pi 5 stays GICv2.
91. ~~**Interrupt-driven block I/O**~~ — `VirtioBlk` WFI-polls `used.idx`
    under a request mutex (yields between waits so peers run). The early-boot
    `SYNC` at `USER_AUX_PHDR_BASE` was `UAccess` memcpy via TTBR0; copies now
    use PTE PA→KVA / `copyout_process` so foreign-AS writes stay preempt-safe.
    virtio-net TX still spins.
92. ~~CPU / arch portability~~ — portable `cpu.h` (`user_tls` / `user_sp` /
    `fault_va`, IRQ save/restore, barriers, icache sync, idle wait);
    AArch64 impl in `arch/aarch64/` (`timer_asm.S`, `trapframe.h`);
    TrapFrame / GIC / MMU / context switch stay under `arch/`
93. ~~virtio-console~~ — builtin `VirtioConsole` (RX/TX + `F_SIZE`); QEMU
    `-device virtconsole` on stdio; `TIOCGWINSZ` + config-change `SIGWINCH`;
    `/dev/console` prefers virtio when present (PL011 early/fallback)
94. ~~fast lookup in link map for dlsym~~ — `std::unordered_map` cookie/name
    indexes on the DynLoad link map + cached DT_SYMTAB/GNU hash per object
95. ~~zygote DynLoad fork inherit~~ — `clone_link_map` copies link map +
    indexes/`dso_next` on fork (shared ELF image bytes); child `dlopen` of
    a preload is a cookie hit (no remap); `zygote_demo` smoke
96. ~~vi insert QoL~~ — BS joins previous line; insert ^W/^U, arrows/Home/End/Del;
    normal-mode `gg`
97. ~~persistent rootfs /home~~ — `mkext4.py --merge-from` updates
    `/tmp/daveos_rootfs.img` in place; `qemu_cmd` / `make run` keep `/home`
    and `etc/{passwd,group,shadow,sudoers,shells}`
98. ~~subspace c++ userland API~~ — zero-copy + Client/Publisher/Subscriber
    (Wait without AsyncWaiter; C++20 WaitAsync); FD close on remove
99. tail -f command and tail -20 support
100. ~~Dynamically link all binaries in /bin~~ — `/bin` + vi + libc demos use
    `PT_INTERP` `/lib/ld-daveos.so` + `DT_NEEDED` `libcdaveos.so`; ld-daveos
    runs `DT_INIT`/`INIT_ARRAY` after relocating the main GOT
~~101. SOCK_SEQPACKET on Unix sockets~~ — `AF_UNIX` `SOCK_SEQPACKET` keeps
    message boundaries (item 186). `AF_INET` `SOCK_SEQPACKET` is still unsupported.
102. ~~Clean up fault reporting~~ — fatal EL0 faults name the signal
    (`SIGSEGV` / `SIGBUS` / `SIGILL` / `SIGTRAP` / `SIGFPE`), decode the ESR
    (class, fault status, access), and when the instruction is a load or
    store print the mnemonic plus the registers it uses. Exit status is
    `128+signal`. A caught handler is not yet delivered; the process is
    still killed.
103. ~~TTY job control~~ — `TIOC{G,S}PGRP` / `tcsetpgrp` / `tcgetpgrp`;
    `SIGTSTP`/`SIGTTIN`/`SIGTTOU`; `waitpid(WUNTRACED|WCONTINUED)`; console
    `^C`/`^Z` → fg pgrp; sh `setpgid` + `tcsetpgrp`, `jobs`/`fg`/`bg` stopped
104. pthread depth: per-thread masks, pthread_kill, attrs/stacks, cancel, rwlocks, timed waits
105. Memory: mprotect, msync, richer mmap, demand paging
106. AIO, POSIX mqueues, named semaphores, realtime signals as a full set — remaining POSIX.1b work is item 267.
107. Locale / iconv / regex / glob — thin or missing vs the standard
108. IPv6, full resolver (getaddrinfo stack), ucontext
109. Many APIs are subsets; errno style is still inconsistent (-errno only on newer calls)
~~110. DaveOS: number in x16, DaveCC/DAVEOS_SYS_* numbers (write is guest 4, fork is 200, …).
Linux: number in x8, Linux numbers (write=64, openat=56, clone=220, …).~~ — done: native SVC uses x8 + Linux `__NR_*` (openat/clone/wait4/pipe2/dup3 shapes); DaveOS-only calls at `DAVEOS_SYS_BASE` (`0x1000+`).
111. Even with a number translator you’d hit missing or different calls: openat, futex, full clone/clone3, mmap/mprotect options, ioctl/fcntl breadth, getrandom, statx, etc. DaveOS is a curated subset, often with Linux-shaped but not Linux-identical semantics (and many still return -1, not -errno). — partly done (small scope): `getrandom` returns real entropy (ChaCha20 seeded from DTB `/chosen/rng-seed`, passed by the run-time launchers with `--rng-seed-from-host`; counter jitter only without it) and `AT_RANDOM` now comes from the same generator; `statx` (`AT_FDCWD`, `AT_EMPTY_PATH`, `AT_SYMLINK_NOFOLLOW`); `fcntl` `F_GETFL`/`F_SETFL`/`F_DUPFD`/`F_DUPFD_CLOEXEC`; `O_APPEND` (also at open); `ioctl` `FIONBIO`/`FIONREAD` (libc `ioctl()` forwards them). `O_NONBLOCK` / `SOCK_NONBLOCK` return `EAGAIN` instead of sleeping on pipes, unix/TCP/UDP/netlink sockets, eventfd, timerfd, pidfd and the console (`pipe2`, `socket`, `socketpair` take the flags; `fcntl` `F_SETFL` and `FIONBIO` set them; libc `read`/`write` set `errno`). `openat` and the other `*at` calls (`mkdirat`, `unlinkat`, `renameat`, `linkat`, `symlinkat`, `readlinkat`, `fchmodat`, `fchownat`) take a directory fd (opened with `O_DIRECTORY`) as the base for relative names; `AT_FDCWD` and absolute names work as before. `renameat`/`linkat` resolve each name from its own directory fd, so two relative names with different bases work. Covered by `/bin/demo/abi_demo` and `/bin/demo/nonblock_demo` in the smoke run. `mmap`/`mprotect` options: `PROT_NONE` is a real no-access page state (survives `fork` for the child; a touch is `SIGSEGV`); unknown `PROT_*` bits → `EINVAL`; `MAP_FIXED_NOREPLACE` → `-EEXIST` on overlap (libc `errno` set from `-errno` for mmap); a free page-aligned address hint in the mmap area is honored, otherwise the allocator picks. Covered by `/bin/demo/mmap_demo` in the smoke run. `futex` (Linux 98): `FUTEX_WAIT`/`FUTEX_WAKE` (`FUTEX_PRIVATE_FLAG` accepted) on the ADDR_WAIT parking; `-EAGAIN` on a mismatched word, `-ETIMEDOUT` on timeout (zero timeout included), `-EINVAL` unaligned, `-EFAULT` bad word, `-ENOSYS` for other ops (bitset, requeue, PI) and `FUTEX_CLOCK_REALTIME`. Waits and wakes are scoped to one process, so a non-PRIVATE futex shared with another process does not wake across it. Covered by `/bin/demo/futex_demo` in the smoke run. `clone`/`clone3` (Linux 220/435): `CLONE_THREAD` (with `CLONE_VM|FS|FILES|SIGHAND`, plus `SYSVSEM`) makes a thread of the caller sharing the address space and fds, starting from the caller's registers with `x0=0` on `child_stack`; `CLONE_SETTLS`, `CLONE_PARENT_SETTID`, `CLONE_CHILD_SETTID` and `CLONE_CHILD_CLEARTID` (zeroed and futex-woken on exit) work for threads; `CLONE_PARENT_SETTID` works for processes too. Linux `exit` (93) ends only a clone thread (`exit_group` and the main thread still end the process). clone3 takes `struct clone_args` (64 or 88 bytes; exit signal only for process clones). Errors are `-errno`: `EINVAL` for unsupported combinations (`CLONE_VM` without `CLONE_THREAD`, `CLONE_CHILD_*` on a process clone, namespace flags), `ENOMEM`/`EAGAIN`/`EFAULT`. libc `fork()` and `daveos_clone()` now set `errno` from the `-errno` value. Covered by `/bin/demo/clone_demo` in the smoke run. Not done: `CLONE_VFORK` and `CLONE_VM` without `CLONE_THREAD` (shared-memory processes), `CLONE_FILES`/`CLONE_FS` without a thread, `RLIMIT_NPROC` does not count threads, signals and the signal mask are per process, `/bin/pidfd` (`CLONE_PIDFD` + waitid, `pidfd_open`, `pidfd_send_signal`) now runs in smoke and passes. Two kernel bugs were behind its earlier SIGILL/hang: EL0 `wfe`/`wfi` trapped (`SCTLR_EL1.nTWE`/`nTWI` were never set, so a user spin loop was killed as an illegal instruction; now they execute as hints, as in Linux), and a signal posted to a thread running user code without a syscall was only delivered on syscall return, so `SIGTERM` never reached a busy loop (now also delivered on EL0 IRQ return). Still open: `PROT_WRITE|PROT_EXEC` does not get execute (W^X), `MAP_SHARED|MAP_ANONYMOUS` is private, `MAP_POPULATE`/`MAP_NORESERVE` are ignored, mprotect on an unmapped range returns a generic error rather than `ENOMEM`.
112. ~~Symbolic links for /lib/ld-linux-aarch64.so.1 and libc.so.6 so that PR_INTERP built for Linux will work~~
113. Linux /lib, /lib64, ld.so.cache, NSS, locale data, etc
114. vDSO: DaveOS publishes a small linux-vdso-like image; glibc expects a fuller Linux vDSO contract.
115. TLS / startup: crt1, TCB, TPIDR_EL0 conventions may diverge from glibc
116. VA / ELF style: DaveOS is tuned for fixed 0x80000000 ET_EXEC and its own DSO arena; Linux PIE + ASLR layout is different.
    - Done: the user VA floor is now `USER_VA_MIN` 0x10000 (was 0x80000000),
      so Linux-style static non-PIE ET_EXEC at 0x400000 loads (`linux_static`
      demo, exit 7). Segments must end at or below `USER_ELF_END` (0x88000000).
      Still open: static-PIE / ET_DYN mains (need a bias load) and dynamic glibc.
117. Kernel features: cgroups, netlink, /proc completeness
    - Done so far: `/proc/{uptime,loadavg,cmdline,version,stat,mounts,filesystems}`
      and `/proc/PID/{stat,cwd,exe,cmdline,environ,maps}`. `cmdline`/`environ`
      are the exec snapshot (NUL-separated); `exe` is the absolute path.
      `maps` walks VMAs, so the reserved stack includes pages not yet faulted
      in. Load averages are the Linux 5-second decay of runnable threads.
      `/proc/stat` counts user, system, and idle ticks (100 Hz) plus ctxt;
      nice, iowait, irq, and guest stay 0. Per-process utime/stime are live.
    - `/proc/sys/kernel` publishes ostype, osrelease, version, hostname,
      domainname, pid_max, and threads-max. hostname, domainname, pid_max,
      and threads-max are writable; hostname is the nodename `uname` returns.
    - Cgroup v2 hierarchy at `/sys/fs/cgroup`: `pids.max` limits live
      processes in the subtree, `cgroup.freeze` parks members, and `cpu.max`
      is a tick quota (100 Hz, so 10000 µs). `cpu.weight` and cpuset wait
      for more than one CPU. Kernel threads are not members.
    - `AF_NETLINK` `NETLINK_ROUTE` dumps links, IPv4 addresses, and the
      connected plus default routes stored on an interface. `RTM_NEWADDR`,
      `RTM_DELADDR`, and default `RTM_NEWROUTE` / `RTM_DELROUTE` update that
      table. Multicast groups and other families wait.
118. io_uring.
119. glibc TLS/TCB/DTV and TLSDESC / __tls_get_addr.
120. Lazy PLT + _dl_runtime_resolve, IFUNC, copy relocs, audit, full search path.
121. Symbol versioning (ignore versions for now)
~~122. Move the dynamic linking out of the kernel and into the userland /lib/ld-daveos.so program~~ — done: ld-daveos maps/relocates DT_NEEDED + mprotect; kernel DynLoad remains for the runtime dlopen syscall until userland dlopen exists.
122. core dumps
123. ~~register dump and stack trace on faults~~ — GPR dump (x0–x28, fp,
    lr, sp) and a frame-pointer backtrace on the fatal-fault path (item 102).
    Kernel sync exceptions get the same dump before the halt.
~~124. ptrace~~
125. pathdb (~/debugger) import.  Needs aarch64 port.  Needs CDDL license attribution.
~~126. symbolic links for cc, ld, ar, etc. that refer to davecc, daveld, archivist, etc.~~ — `/bin/cc` and `/bin/c++` point at `davecc`, `/bin/ld` at `daveld`, `/bin/ar` at `archivist`, `/bin/as` at `aarch64asm`, and `/bin/readelf` at `elfdump`. They are fast symlinks in the ext4 root image, and a later merge keeps them.
127. davefs longer filenames — `DAVEFS_NAME_MAX` is 28 on disk; needs a
    format bump (or a new fs) before real source trees fit comfortably.
128. More virtio-mmio slots when leaving QEMU virt — `BOARD_VIRTIO_MMIO_COUNT`
    is 32 because that is the virt machine, not a soft kernel cap.
129. Larger user VA windows — brk (~224 MiB) and anon mmap (512 MiB) are
    layout limits in `vmm.h`; redesign for big heaps / many mappings.
130. ~~concept of nice in the kernel and a way to set it from userland and shell~~ —
    per-process nice -20..19 (`PROC_NICE_MIN`/`MAX`). `SCHED_OTHER` threads
    share `PROC_USER_PRIO` (32) and nice only changes the timeslice (item
    165). `setpriority`/`getpriority` (`PRIO_PROCESS` only), nice inherited
    on fork/clone; `/bin/nice` (real) and `/bin/renice`; procfs reports
    PRI = 20+nice and NI, so `top`/`ps -l` show true values. Lowering nice
    needs root. `PRIO_PGRP`/`PRIO_USER` unsupported.
131. ~~move the tcp ports used by adastra down below 1024, something that is really old and not used now.~~ — StageZero 6522→512, Capcom 6523→513, Flight Director 6524→514 (the retired exec/login/shell ports) in `init.cc` and `etc/flight/computes/localhost.pb.txt`. AdAstra defaults in `~/adastra` are unchanged.
132. USB support for block devices, keyboard and ttys
133. ~~dmesg support~~ — kernel log ring (64 KiB, oldest lines dropped)
    mirrored to the console. `dmesg` prints it (`-c` print-and-clear, `-C`
    clear, `-n 0` console off, `-n 1`–`8` console on). Same bytes at
    `/dev/kmsg` (snapshot at open; writes append) and
    `/proc/sys/kernel/printk` (0 or 1). `syslog(2)` is the Linux action set.
134. ifconfig improvements: add -a flag and others
135. ~~Move system binaries from /bin to /sbin and add /sbin to root's path.~~ — `init`, `getty`, `login`, `halt` (with `poweroff`/`reboot`), `insmod`, `rmmod`, `lsmod`, `ifconfig`, `route`, `dhcp`, `mount`, `umount`, `telnetd` now live in `/sbin` (rootfs via `--bin sbin/NAME`, kernel-embedded ones seeded into `/sbin`). `login` gives root `PATH=/sbin:/bin`; others get `/bin`. `sudo` runs commands with `/sbin:/bin` (secure_path). `/etc/profile` no longer resets PATH; `~/.profile` prepends `$HOME/bin`. AdAstra daemons stay in `/bin`.
136. ~~.profile file for the shell~~ — a login shell (argv[0] starts with `-`, or `-l`/`--login`) sources `/etc/profile` then `$HOME/.profile`; missing files are skipped. `login` execs the shell as `-sh`. `etc/profile` and `etc/skel/profile` go into the image, `mkext4` owns `/home/dallison/.profile` as dallison (1000), and the kernel seeds the same files when absent. `/etc/profile` sets `DAVEOS_LOGIN=1`.
137. ~~getenv speedup, setenv and putenv~~ in libc
~~138. fcntl depth: add full set of POSIX fcntl commands~~ — `F_DUPFD` / `F_DUPFD_CLOEXEC`, `F_GETFD` / `F_SETFD`, `F_GETFL` / `F_SETFL` (including `O_ASYNC`), `F_GETOWN` / `F_SETOWN`, `F_GETSIG` / `F_SETSIG`, process and OFD record locks (`F_OFD_GETLK` / `F_OFD_SETLK` / `F_OFD_SETLKW`), and pipe size are implemented. With `O_ASYNC` and an owner, pipe readiness delivers `SIGIO` (or the `F_SETSIG` number). `F_NOTIFY` / leases are still later. `thread_demo` checks owner, `F_GETSIG`, a pipe `SIGIO`, and OFD lock sharing / last-close drop.
139. ~~process reaping if parent process dies~~
140. ~~physical memory accounting.  Detailed accounting of each physical page showing kernel (shared and local), pipes, network buffers, process (local and shared) and free memory.  Userland program to show it~~
141. ~~timeout command~~
142. ~~file command~~
143. sandboxing/namespaces in the kernel
144. ~~ldd command~~ — `/bin/ldd FILE...` lists PT_INTERP and each DT_NEEDED, resolved through `/lib` then `/bin` as ld-daveos does; dependencies of libraries are listed indented once each. Static files print "not a dynamic executable".
145. ~~lspci command~~ — kernel `/proc/pci` lists the bus-0 functions from config space (raw BAR words, no sizing writes); `/bin/lspci [-v]` decodes class, vendor:device, BARs and INTx routing.
146. ~~blkid command~~ — kernel `/proc/blkid` probes the root disk (`vda`) and the RamDisk (`ramdisk`) and lists each recognized superblock: ext4 with UUID and label, davefs with type only. `/bin/blkid [NAME...]` prints `/dev/NAME: LABEL=... UUID=... TYPE=...`. Raw block reads from userland are not wired yet, so `vda` has no `/dev` node.
147. ~~pseudo terminal (pty) support~~ — `/dev/ptmx` (rdev 6) opens a master and allocates a pair; `/dev/pts/N` (N < 16, rdev 256+N, mode 0620) is the slave. The slave runs a termios line discipline: ICRNL, canonical input with VERASE/VKILL/VEOF, ECHO/ECHOE/ECHOK/ECHOCTL, ONLCR output, raw mode, ISIG (VINTR/VQUIT/VSUSP signal the slave's foreground group), and non-canonical reads honor VMIN/VTIME. TCGETS/TCSETS/TCSETSW/TCSETSF, TIOCGPTN, TIOCSPTLCK, TIOCGWINSZ/TIOCSWINSZ (SIGWINCH), FIONREAD, TIOCSCTTY, TIOCGPGRP/TIOCSPGRP work on pty ends. The console answers TCGETS/TCSETS and applies input flags, ISIG, and non-canonical VMIN/VTIME (ENOTTY on non-terminals). libc has `posix_openpt`, `grantpt`, `unlockpt`, `ptsname(_r)`, `openpty`, `tcgetattr`, `tcsetattr`, `cfmakeraw`. `telnetd` runs `/bin/sh` on a pty slave in raw mode and relays the socket to the master. `/bin/ptytest` self-checks the driver and runs in the smoke boot.
148. firewall (iptables)
149. network bridging (vnics)
150. ~~enforce VMIN/VTIME on ptys~~ — A non-canonical pty slave read waits on `VMIN` and `VTIME`, as in item 185. `O_NONBLOCK` returns what is queued or `EAGAIN`. Canonical reads are unchanged. `/bin/ptytest` covers the four `VMIN`/`VTIME` cases.
151. ~~Console termios is advisory only. Console ISIG still uses the old kernel path.~~ — Console input applies `ICRNL`, `IGNCR`, and `INLCR`. When `ISIG` is set, `VINTR`, `VQUIT`, and `VSUSP` signal the foreground group. A group that ignores `SIGINT` still receives the interrupt byte, so the shell can cancel the line. Non-canonical console reads honor `VMIN` and `VTIME`. The console does not assemble canonical lines or echo them: `login`, the shell, and the password prompts read one byte and echo it themselves. Output is still always newline to CR LF.
152. ~~pci.h and pci.cc is C style, convert it to a class~~ — `Pci` is a class with a global instance `pci`, as `Pmm`/`Klog` are. Config access and the BAR-window allocator (`mmio32_next_`, now a member instead of a file global) are private; `find_class`, `memory_bar`, `enable_memory_and_bus_master`, `intx_irq` and `format_devices` are the public API used by `xhci.cc` and `procfs.cc`.
153. ~~ioctl handling in syscall.cc should be in the device itself, not here.~~ — `Device::ioctl` dispatches device-specific requests (`ConsoleDevice`, `PtyEnd`, `PipeDevice`); `File::ioctl` handles open-file `FIONBIO` and regular-file `FIONREAD` before delegating to the device, and `__NR_ioctl` in `syscall.cc` calls `FdTable::ioctl`.
154. Do we need to support Asymmetric Multi Processing (AMP) for a safety mode?  The BKL is fine for most SMP cases as this isn't Linux.
~~155. Move all aarch64-dependent code from the portable kernel directory into architecture-specific directories and make portable functions to access them.~~ — done: `kernel/` has no AArch64 descriptors, system registers, or asm. Portable interfaces are `cpu.h` (CPU primitives, TLB invalidation, CRC32, `cpu_arch_name`), `intc.h` (`Intc` IRQ tokens; GICv2/GICv3 in `arch/aarch64/gic.cc`), `fault.h` (`SyncTrap` and fault decode; `arch/aarch64/fault.cc`), `smp.h`, `timer.h`, `trapframe.h` and `abi.h` (ELF machine and relocation kinds) under `arch/aarch64/`, and `pgtable.h` (page-table roots, leaves with COW/shared/locked markers, `install`/`lookup`/`next`, and root activation). The descriptor format and walker are in `arch/aarch64/pgtable.cc`; `vmm.cc` and `uaccess.cc` now handle only VMAs, COW and lock policy. Still AArch64 by design: board data in `plat/qemu-virt` (including the early boot MMU in `plat/qemu-virt/mmu.cc`), and the Linux ABI numbers in `arch/aarch64/syscall_abi.h`.
156. Add kernel symbols for backtrace reporting of kernel crashes.
~~157. wolfSSL, Mbed TLS or BearSSL.  Probably MbedTLS~~ — Mbed TLS 4.1.2 LTS + TF-PSA-Crypto (`@mbedtls_src//:mbedtls`, built with DaveCC via `third_party/BUILD.mbedtls`) provides TLS 1.2 and TLS 1.3 for `tls::Client` in `/bin/curl` and `/bin/wget`. Root CA bundle ships at `/etc/ssl/certs/ca-certificates.crt` and `/etc/ssl/cert.pem`.
~~158. New single-process AdAstra integration.  This is the latest branch in the adastra repo and has a single process for flight_director, capcom and stagezero.  Integrate it~~ — `/bin/adastra` (adastra `combined/`, pinned to adastra `main` 0ecc62d) runs StageZero, Capcom and Flight Director in one process on ports 512/513/514. `/sbin/init` starts it and waits for its readiness notify. The separate `stagezero`, `capcom` and `flight_director` binaries are no longer in the rootfs; `flight` stays.
~~159. FdTable::setsockopt seems to be a stub, complete it~~ — `File::SockOpts` stores per-socket `SO_REUSEADDR`, `SO_REUSEPORT`, `SO_BROADCAST`, `SO_KEEPALIVE`, `SO_SNDBUF`, `SO_RCVBUF`, `SO_ERROR`, and `TCP_NODELAY`. `FdTable::setsockopt` validates `optlen`, copies in the option value, updates `SockOpts` (clamping buffer sizes to 4 KiB–4 MiB), and rejects read-only or unknown options; `FdTable::getsockopt` returns the stored values (plus `SO_TYPE`, `SO_PEERCRED`, and read-and-clear `SO_ERROR`).
160. ~~`pthread_create` ignores `pthread_attr` (stack, stack size, detach state, guard size).~~ — `pthread_attr_t` stores detach state, stack size, stack address and guard size. `THREAD_CREATE` takes a `DaveOsThreadCreate` (x4 = 0 keeps the old 256 KiB joinable stack). A kernel stack is one mapping with a `PROT_NONE` guard below the usable pages and is unmapped on exit; a caller-supplied stack is not. `PTHREAD_CREATE_DETACHED` is set before the thread is made runnable. `thread_demo` checks the guard in `/proc/self/maps`, a caller-owned stack, and join/detach errors.
161. ~~No `pthread_once`, reader-writer locks, or cancellation. `pthread_kill` / `tgkill` are missing; `kill` is process-wide only.~~ — `pthread_once` runs the init once (`PTHREAD_ONCE_INIT` is 0). `pthread_rwlock_t` counts readers in the low bits of `state`, sets a writer-waiting bit so new readers wait, and records the writer. `tgkill` queues any other signal on that tid; `SIGKILL`, `SIGSTOP`, and `SIGCONT` stay process-wide. `thread_demo` checks once, the rwlock, and a directed `SIGUSR1`. Cancellation is still later.
162. ~~`pthread_cond_timedwait` ignores the deadline and waits forever. Timed mutexes are missing too.~~ — both wait on the realtime absolute deadline through `__davecc_addr_wait` and return `ETIMEDOUT`. `thread_demo` checks a past cond deadline, a signaled cond, and a timed mutex.
163. ~~`pthread_sigmask` is the same process-wide mask as `sigprocmask`. A signal is not delivered to one unblocked thread.~~ — each thread has its own blocked set, copied from its creator. `sigprocmask` and `pthread_sigmask` change the caller. Fork copies the forking thread's mask; exec clears it. Delivery uses the running thread's mask, prefers a thread-directed pending bit, then a process-directed one. A process-directed signal wakes a thread that does not block it. `thread_demo` blocks `SIGUSR1` in one thread and in the main thread and checks which thread runs the handler.
164. ~~`RLIMIT_NPROC` counts processes only, not threads.~~ — the soft limit is the number of tasks for the caller's real uid: each non-exited user thread, plus one for a zombie that no longer has a thread. `fork`, `clone` of a thread, and `THREAD_CREATE` fail with `EAGAIN` at the limit. `thread_demo` reads the count from `/proc`, sets the soft limit to that count (create and `fork` fail), then to one higher (one thread is allowed, the next is not).
165. ~~`sched_setscheduler` returns `ENOTSUP`. Nice is strict priority, so a nice-0 thread starves a nice-19 thread instead of sharing the CPU (`SCHED_OTHER`).~~ — `SCHED_OTHER` threads share `PROC_USER_PRIO`. Nice only sets the 100 Hz slice, `clamp(10 - nice/2, 1, 20)` ticks (nice 0 is 10, nice 19 is 1); an expired slice rotates to a same-priority peer. `SCHED_RR` uses a fixed 10-tick slice at the same priority. `SCHED_FIFO` is not timesliced: Linux rt priority 1..99 maps onto 31..21, below kernel threads and above `SCHED_OTHER`, and needs euid 0. `SCHED_RESET_ON_FORK` makes the forked child `SCHED_OTHER` with nice 0. `thread_demo` checks the policy calls and that a nice-0 spinner leaves the CPU for a nice-19 child.
166. ~~`pread` is `lseek` + `read` + `lseek` and races with another thread on the same descriptor. No positioned `pwrite`.~~ — `pread64` and `pwrite64` read and write a regular file at a given offset and leave the file position unchanged. `pwrite` honors that offset even when the descriptor is `O_APPEND`. A pipe or other non-seekable file returns `ESPIPE`, and a negative offset returns `EINVAL`. `thread_demo` checks the position, append, pipe, and two threads reading different offsets while a third seeks the same descriptor.
167. ~~`flock` returns success and does nothing. No record locks (`F_GETLK` / `F_SETLK` / `F_SETLKW`).~~ — `flock` is owned by the open file description: `dup` and `fork` share it, a second `open` conflicts, and the lock drops when the last reference closes. Shared locks coexist; an exclusive lock conflicts with either, and `LOCK_NB` returns `EAGAIN`. POSIX record locks are owned by the process. `F_SETLK` returns `EAGAIN` on conflict, `F_SETLKW` sleeps until the range is free or returns `EDEADLK`, and `F_GETLK` reports the blocking lock. Closing any descriptor for the file drops that process's record locks on it. The two lock spaces do not interfere. `thread_demo` checks sharing, conflict, wake-up, close, and deadlock.
168. ~~libc `F_GETPIPE_SZ` always returns 65536 and `F_SETPIPE_SZ` returns 0. Neither calls the kernel (the pipe capacity already exists there).~~ — both commands reach the pipe. The size rounds up to a power-of-two number of pages (minimum 4096, maximum 1 MiB). A shrink below the buffered byte count returns `EBUSY`, a non-pipe returns `EINVAL`, and a request above the maximum returns `EPERM`. Growing the pipe wakes a writer blocked on a full ring. `thread_demo` checks the rounding, the errors, that bytes survive a resize, and that a blocked writer finishes after the pipe grows.
169. ~~`umask` remembers a value and never applies it to `open` or `mkdir`.~~ — the mask lives on the process (default `022`), `umask` returns the previous value, and `fork` copies it. `open` with `O_CREAT` and `mkdir` create the node as `(mode & ~umask)`; opening a file that already exists leaves its mode alone. `thread_demo` checks the default, both creation paths, an existing file, and that a child inherits the mask.
170. ~~No FIFOs (`mkfifo`).~~ — `mknodat` of `S_IFIFO` creates a named pipe, and the mode is `(mode & ~umask)`. `open` for read or write blocks until the other direction is open; `O_WRONLY|O_NONBLOCK` with no reader returns `ENXIO`, and `O_RDONLY|O_NONBLOCK` returns at once. The pipe buffer lives while any end is open and is discarded on the last close. The same call with `S_IFCHR` or `S_IFBLK` creates a device node; the device number is `(major << 20) | minor`, and major 0 is the built-in rdev. `/bin/mknod` is that call from the shell (`p`, or `b`/`c`/`u` plus major and minor). `thread_demo` checks the mode, `EEXIST`, `ENXIO`, a blocking reader/writer pair, end-of-file after the writer closes, and `mknod` of a FIFO, the null device, and a block node.
171. ~~`sem_init` ignores `pshared` (no process-shared unnamed semaphore). No `sem_open`, no POSIX message queues, no asynchronous I/O.~~ — `sem_init` rejects a bad `pshared` or a count above `SEM_VALUE_MAX`, and `sem_wait` / `sem_post` sleep on the count. A private page is still matched by virtual address inside the process. A `MAP_SHARED` page is matched by the physical address of the word, so a waiter in another process is woken; `FUTEX_PRIVATE` keeps the virtual key. `sem_open` / `sem_close` / `sem_unlink` are a shared mapping of `/dev/shm/sem.<name>`. POSIX message queues are kernel objects: `mq_open` returns a descriptor, messages leave in priority order, `O_NONBLOCK` and `mq_timedsend` / `mq_timedreceive` wait or time out, and `mq_notify` posts one signal when the queue goes from empty to one message (`SIGEV_THREAD` starts a thread, item 186; a fifth blocked sender or receiver on the same queue returns `EAGAIN`). `aio_read` / `aio_write` are queued to a kernel worker (item 186), and `aio_error`, `aio_return`, `aio_suspend`, `aio_cancel`, and `lio_listio` report that thread. `thread_demo` checks the semaphore errors, a waking waiter, a shared unnamed semaphore, `sem_open`, queue priority, a full nonblocking queue, notification, and asynchronous read and write.
172. ~~`getaddrinfo` is not built for DaveOS. No IPv6.~~ — `inet_pton` / `inet_ntop` parse IPv6 text, including `::` and an IPv4 tail. `getaddrinfo` resolves a numeric address, `localhost`, or a null node (`AI_PASSIVE` is the wildcard, otherwise the loopback), plus a port number or a small service table. There is no DNS. The kernel speaks IPv6 on Ethernet and on `lo`: neighbor solicitations, ICMPv6 echo, UDP, and TCP. An `AF_INET6` socket is IPv6 only. `::1` is configured on loopback; other interfaces grow a link-local address, and a router advertisement or `ifconfig` adds a global one. `thread_demo` checks the text form, `getaddrinfo`, a UDP and TCP exchange on `::1`, and an echo to `::1`.
173. ~~`regcomp` / `regexec` handle only `.`, `*`, `^`, and `$`. `setlocale` accepts only `C` and `POSIX`. No `iconv`, no `glob`.~~ — `regcomp` compiles a basic or extended pattern: concatenation, `|`, groups, `.`, `*`, `+`, `?`, `{n,m}`, `^`, `$`, and bracket expressions, with `REG_ICASE`, `REG_NEWLINE`, and `REG_NOSUB`. A quantifier stops after 128 repetitions, and a match that nests more than 800 calls fails as a non-match. `setlocale` accepts `C`, `POSIX`, `C.UTF-8`, `en_US`, and `en_US.UTF-8` (and the `utf8` spellings of those); collation and `localeconv` stay the C locale. `iconv` converts UTF-8, ISO-8859-1, ASCII, UTF-16, and `WCHAR_T`. `glob` expands `*`, `?`, and `[]` one directory component at a time (`GLOB_MARK`, `GLOB_NOCHECK`, `GLOB_APPEND`, `GLOB_DOOFFS`, `GLOB_NOSORT`, `GLOB_ERR`). `thread_demo` checks a class, a group, a basic expression, case folding, `iconv`, the locale name, and a directory glob.
~~174. `dlerror` returns a fixed string. `dlclose` does not unmap the object or run fini arrays.~~ — `dlerror` returns the last `dlopen` / `dlsym` / `dlclose` message once, then NULL. The last `dlclose` of an object this process mapped fills a `daveos_dlclose_info`, libc runs `DT_FINI_ARRAY` in reverse and then `DT_FINI`, and a second call unmaps those pages. A shared reference and the pinned executable stay mapped. Dependencies loaded for the object stay until process exit. `thread_demo` checks the messages, a non-final close, the destructor, and that the mapping is gone.
~~175. `openlog`, `syslog`, and `closelog` are empty.~~ — `openlog` keeps an ident, options, and facility (`0` leaves the facility at `LOG_USER`). `syslog` sends an RFC 5424 message (`<pri>1 timestamp host app procid - - message`, UTF-8 byte-order mark on the text) to the `/dev/log` datagram socket. `/sbin/syslogd` (`-n` stays in the foreground) appends each datagram to `/var/log/syslog`, including RFC 3164 messages. If the socket is down, the same text goes to `/dev/kmsg`, or to `/dev/console` when `LOG_CONS` is set and that write fails. `LOG_PERROR` also writes stderr. `setlogmask` drops masked levels. `closelog` closes the socket and clears the ident. Flight and `rcS` start the daemon. `thread_demo` starts it, checks the priority, a kept ident, the pid, the mask, `LOG_LOCAL0`, a bare message after `closelog`, `LOG_PERROR`, and a raw RFC 3164 datagram.
~~176. Some libc calls return `-1` with `errno` unset or forced to `EIO` (`sigaction` does this) instead of the kernel's error.~~ — The kernel returns `-DAVEOS_E*` (`ENOENT` is `-1` because that value is 1). `open`, `close`, `read`, `write`, `lseek`, `sigaction`, and `sigprocmask` return `-1` and set that errno. A missing file is `ENOENT`, a bad descriptor is `EINVAL`, a pipe seek is `ESPIPE`, a write to a pipe with no reader is `EPIPE`, an inappropriate ioctl is `ENOTTY`, and a bad ioctl pointer is `EFAULT`. `thread_demo` checks the mask, a missing file, a bad close, an existing directory, a missing exec, a pipe seek, and a bad `FIONBIO` pointer.
~~177. `ucontext` (`getcontext`, `setcontext`, `makecontext`) is not implemented.~~ — `getcontext` and `swapcontext` save the general registers, stack pointer, and NZCV, and `setcontext` restores them. `makecontext` builds a context on `uc_stack` that calls the function with up to eight register arguments; when it returns, `uc_link` is resumed, or the process exits if the link is null. The signal mask is saved and restored with the context. `thread_demo` checks a null context, a `getcontext` / `setcontext` round trip, and a two-argument function that returns through its link.
~~178. `mmap` / `mprotect` holes: `PROT_WRITE|PROT_EXEC` is not executable; `mprotect` of an unmapped range is not `ENOMEM`; `MAP_SHARED` is tmpfs only; `MAP_SHARED|MAP_ANONYMOUS` is private; `MAP_POPULATE` and `MAP_NORESERVE` are ignored; no `msync`, demand paging, swap, or `MCL_ONFAULT`.~~ — `PROT_WRITE|PROT_EXEC` is executable. `mprotect` of an unmapped range returns `ENOMEM` and changes nothing. `MAP_SHARED` of a davefs file uses that file's page cache, and `msync` writes the cache back; `MAP_SHARED|MAP_ANONYMOUS` stays shared across `fork`. Writable anonymous pages are demand-zero until the first write, and `MAP_POPULATE` allocates them at `mmap`. `MAP_NORESERVE` is accepted. `mlockall(MCL_FUTURE|MCL_ONFAULT)` locks a page when it faults and leaves demand faults enabled. There is still no swap. `thread_demo` executes a `ret` it just stored, checks the unmapped `mprotect`, a shared anonymous `fork`, a shared file and `msync`, both map flags, and `MCL_ONFAULT`.
~~179. size command~~ — `/bin/size` prints Berkeley text, data, and bss totals for each ELF file (allocated executable or read-only bytes, writable contents, and `SHT_NOBITS`). `-A` lists every section, and `-d`, `-o`, and `-x` select the radix. With no file it reads `a.out`. It does not open archive members.
~~180. reboot doesn't work in qemu~~ — `reboot` is PSCI `SYSTEM_RESET`, and QEMU starts the kernel again. The second boot used to die: a path walk refused any name of 28 bytes or more, which is the davefs limit, so an ext4 file with a longer name could be created and then not looked up. Capcom's `/tmp/capcom-<timestamp>.pb` is 29 bytes. The next boot's open tried to create it again, got `EEXIST`, and aborted; init exited and the kernel halted. Ext4 lookup now allows a component of up to 255 bytes. A davefs name is still at most 28 bytes (item 127).
~~181. Memory: no swap. A `MAP_PRIVATE` file map is copied at `mmap`. `MAP_NORESERVE` does not change commit accounting. No `posix_madvise`. `mlockall(MCL_CURRENT|MCL_ONFAULT)` does not lock pages that are already resident.~~ — `posix_madvise` accepts the five POSIX advices. `POSIX_MADV_DONTNEED` returns a private anonymous page to demand-zero, and on a private file page it drops the copy so the next fault reads the file again. `POSIX_MADV_WILLNEED` faults pages in. The other three advices succeed as hints. An unmapped range is `ENOMEM` and a bad advice is `EINVAL`. `mlockall(MCL_CURRENT|MCL_ONFAULT)` locks private frames the process already owns and leaves demand faults on. A `MAP_PRIVATE` file map stays unmapped until a fault copies that one page from the file. `MAP_POPULATE` and `mlockall(MCL_FUTURE)` still fill it at `mmap`. Writable private `mmap` and `brk` charge `Committed_AS` up to `CommitLimit` (RAM; there is no swap) and return `ENOMEM` past it. `MAP_NORESERVE` is not charged, and a read-only map is not charged until `mprotect` adds write. `/proc/meminfo` reports `CommitLimit` and `Committed_AS`. `/proc/PID/status` reports `VmLck` and `VmRSS`. `thread_demo` checks the advice, the unmapped range, `VmLck`, the commit charge, a private file fault, and `VmRSS`. There is still no swap.
~~182. Files: no `sync`, `fsync`, or `fdatasync` (`/bin/sync` succeeds without flushing). No `posix_fadvise` or `posix_fallocate`. No path `truncate` (`ftruncate` exists). `fcntl` has no `F_GETOWN` or `F_SETOWN`. `O_NOFOLLOW` is not applied on open. A davefs directory entry holds a 28-byte name.~~ — `sync`, `fsync`, and `fdatasync` write back a file's shared pages and flush the root block device (`VIRTIO_BLK_T_FLUSH` when the device offers it). `/bin/sync` calls `sync`. `truncate` follows a path and resizes the file. `posix_fallocate` extends a regular file with zeros; `posix_fadvise` accepts the six POSIX advices and returns `ESPIPE` for a pipe. `F_GETOWN` / `F_SETOWN` store an owner pid (a missing pid is `ESRCH`). With `O_ASYNC`, pipe readiness delivers `SIGIO` (item 138). `O_NOFOLLOW` returns `ELOOP` on a final symlink. A davefs directory entry still holds a 28-byte name (item 127). `thread_demo` checks the flush calls, `truncate`, allocate, advice, the owner pid, and `O_NOFOLLOW`.
~~183. Signals and time: `alarm` returns 0 and never delivers `SIGALRM`. No `pause`, `sigsuspend`, `sigpending`, `sigwait`, `sigqueue`, or `timer_create`, so realtime signals are not queued. A hardware fault kills the process instead of running a caught handler. The timezone database falls back to UTC.~~ — `alarm` is `setitimer(ITIMER_REAL)` and delivers `SIGALRM`. `pause` is `sigsuspend` of the current mask. `sigpending`, `sigsuspend`, `sigwait` / `sigtimedwait`, and `sigqueue` work. `sigqueue` holds four values of signals 1–31; numbers above 31 are still not assigned, and `kill` still coalesces. `timer_create` supports `SIGEV_SIGNAL` and `SIGEV_NONE` on `CLOCK_REALTIME` and `CLOCK_MONOTONIC`. `SIGEV_THREAD` returns `ENOTSUP`. `ITIMER_VIRTUAL` and `ITIMER_PROF` return `EINVAL`. A caught hardware fault runs the handler. A fault inside that handler, a blocked signal, or the default action still kills. Timezone queries use a small built-in table (UTC, America/Los_Angeles, America/New_York, Europe/London, Asia/Tokyo, and a few links). US daylight time uses the 2007 rule for every year. The zone is `TZ` when set, otherwise the text of `/etc/localtime`, otherwise UTC. `thread_demo` checks the alarm, the queued values, `sigsuspend`, a timer, a caught and an uncaught fault, and Los Angeles standard and daylight time.
~~184. Threads: no cancellation. No robust mutexes. No `vfork`.~~ — Cancellation is deferred. `pthread_testcancel`, `pthread_join`, `pthread_cond_wait`, `pthread_cond_timedwait`, `read`, `write`, `sleep`, and `nanosleep` act on it, and `pthread_cancel` wakes a thread blocked in one of those waits (`THREAD_KICK`). `PTHREAD_CANCEL_ASYNCHRONOUS` is `ENOTSUP`. There are no cleanup handlers. A robust mutex reports `EOWNERDEAD` when the owner exits while holding it. `pthread_mutex_consistent` makes it usable again. Unlocking it without that call leaves it `ENOTRECOVERABLE`. `vfork` does not return in the parent until the child execs or exits. The child has its own copy of the address space. `thread_demo` checks a disabled-then-enabled cancel, cancel of a condition wait / blocked read / sleep, both robust outcomes, and a `vfork` child whose write does not show up in the parent.
~~185. Terminals: `VMIN` and `VTIME` are stored and not enforced. Console termios is advisory, and console `ISIG` uses its own path.~~ — A non-canonical read honors `VMIN` and `VTIME` (deciseconds), on a pty slave and on the console. `MIN > 0` and `TIME == 0` waits for that many bytes. `MIN == 0` and `TIME > 0` returns on the first byte, or with zero when the timer expires. `MIN > 0` and `TIME > 0` waits for the first byte, then returns at `MIN` bytes or when `TIME` passes between bytes. `MIN == 0` and `TIME == 0` returns what is already queued, or zero. The threshold is never above the caller's buffer. `O_NONBLOCK` returns what is queued or `EAGAIN`. The deadline is the CPU-0 timer, shared with timerfd. Console input uses the stored `ICRNL`, `IGNCR`, and `INLCR`, and `ISIG` signals `VINTR`, `VQUIT`, and `VSUSP` when that flag is set. A foreground group that ignores `SIGINT` still receives the interrupt byte. The console still does not assemble canonical lines or echo: the programs that read it do. Output is still always newline to CR LF. There is no baud rate.
~~186. Network and asynchronous I/O: `getaddrinfo` has no DNS. No `getifaddrs` or `if_nametoindex`. IPv6 has no fragmentation and no IPv4-mapped addresses. No `SOCK_SEQPACKET`. `mq_notify` with `SIGEV_THREAD` returns `ENOTSUP`. Asynchronous I/O runs on a thread in the process.~~ — `getifaddrs` and `if_nametoindex` / `if_indextoname` list the interfaces the kernel has registered. `lo` is up, with `127.0.0.1` and `::1`. `getaddrinfo` reads `/etc/hosts`, then sends one UDP A query and one AAAA query to the first `nameserver` in `/etc/resolv.conf`. There is no search list, no TCP fallback, and no CNAME chase. A name the server says is missing is `EAI_NONAME`. If the query cannot be completed, `getaddrinfo` returns `EAI_AGAIN`. An `AF_INET6` UDP datagram bigger than the 1500-byte IPv6 MTU is fragmented and reassembled, including on `lo`, up to 4096 bytes of payload and an 8192-byte buffer. An unfinished datagram can be replaced; there is no reassembly timeout. An `AF_INET6` UDP socket may send to an IPv4-mapped address, and a socket bound to `::` receives IPv4 as a mapped address. A socket bound to a real IPv6 address does not, TCP does not, and a mapped datagram still has to fit one IPv4 frame. `AF_UNIX` `SOCK_SEQPACKET` keeps message boundaries. `AF_INET` `SOCK_SEQPACKET` is not supported. `mq_notify` with `SIGEV_THREAD` blocks signal 31 and starts the notify function on a new thread. One process has one such target. `sigev_notify_attributes` is ignored. `timer_create` with `SIGEV_THREAD` is still `ENOTSUP`. `aio_read` and `aio_write` are queued to a kernel worker, which runs the positioned transfer in the caller's address space. `lio_listio` still ignores `sevp`, and cancel is best-effort once the worker has started. `thread_demo` checks the interface list, a hosts entry, a loopback DNS reply, a fragmented datagram, a mapped address, a seqpacket pair, thread notification, and the existing asynchronous read and write.
~~187. C library: locale names are accepted, but collation, character classes, and `localeconv` stay the C locale. No message catalogs. `iconv` covers UTF-8, ISO-8859-1, ASCII, UTF-16, and `wchar_t`. Wide-character scanning is incomplete. Regex backreferences `\1` through `\9` name a group that has already closed, in basic and extended patterns. A missing or still-open group is `REG_ESUBREG`. `REG_ICASE` folds ASCII in the backreference. There is no group 10.~~ — `localeconv` fills `en_US` numeric and monetary fields (`thousands_sep`, `$`, grouping). `catopen` / `catgets` / `catclose` read a text catalog (`set msg text…`, `NLSPATH` / `%N`). `iconv` also converts Windows-1252 and ISO-8859-15. `wprintf` / `wscanf` / `vwprintf` / `vwscanf` exist; `swscanf` / `fwscanf` scan `%d` / `%s` / `%ls` / `%c` / `%lc` as wide. Regex accepts `[[:alpha:]]` and friends (`REG_ECTYPE` / `REG_ECOLLATE` for bad or unimplemented classes). Collation and Unicode ctype above ASCII are still the C map. `thread_demo` covers the new paths. 
187a. The dynamic linker has no lazy binding, IFUNC, symbol versions, or copy relocations, and `dlclose` leaves a library's dependencies mapped. 
187b. A dynamic main can be a position-independent executable. `daveld -pie` and `davecc -pie` write an `ET_DYN` image with an entry point, a program interpreter, program headers, and relative relocations, laid out from address 0. The kernel maps that image at the fixed `USER_CODE_BASE` (`0x80000000`), and `ld-daveos` adds that bias when it relocates the main, its TLS, and its constructors. An `ET_EXEC` main still has bias 0. `pie_demo` is the one such program; the other binaries stay fixed-address. Combining `-pie` with `-static`, `-shared`, or `-r` is rejected. Address-space layout randomization is still not done: every PIE loads at the same address.
~~188. Utilities: no `make`, `bc`, `ed`, `expr`, `stty`, `id`, `comm`, `join`, `paste`, `csplit`, `pax`, or `getconf`. `/bin/tail` has no follow mode.~~ — `/bin/make` runs explicit rules. A recipe line may start with a tab or with spaces. `VAR = value`, `$(VAR)`, `${VAR}`, `$V`, and command-line `name=value` expand from the makefile, the command line, or the environment. A target is skipped when its file exists and is strictly newer than every dependency; a file with no rule is up to date when it exists. `.PHONY` is always rebuilt. `-n` prints commands and `-s` stays quiet. There are no pattern rules and no suffix rules. `/bin/bc` is 64-bit integer arithmetic with no scale: `+ - * / % ^`, variables, and assignment. `^` is an integer power, a negative exponent is an error, and `0^0` is 1. `/bin/ed` reads a script from stdin: addresses, `a` `i` `c` `d` `p` `n` `w` `q`, and a literal `s/old/new/` with `g`. Text for `a`, `i`, and `c` ends at a line that is only `.`, and `q` always quits. `/bin/expr` evaluates one expression from its arguments. `/bin/id` prints the effective user and group (`-u`, `-g`, `-G`, `-n`); the shell no longer has an `id` builtin. `/bin/stty` shows and sets the stored termios flags (`sane`, `raw`, `echo`, `icanon`, `isig`, and the control characters). There is no baud rate. Non-canonical reads honor `VMIN` and `VTIME`. `/bin/comm`, `/bin/paste`, and `/bin/join` are the usual sorted-file tools. `/bin/csplit` splits on a line number or `/regex/`, and `{n}` repeats the previous pattern. `/bin/pax` reads and writes ustar through the same format as `/bin/tar` (`-w` write, `-r` read, neither lists). It does not copy between directories. `/bin/getconf` prints a `sysconf` value, or `undefined` when the system does not provide it. With a path, `PATH_MAX`, `NAME_MAX`, `PIPE_BUF`, `LINK_MAX`, and `FILESIZEBITS` are the DaveOS limits. `/bin/tail -f` keeps reading: a regular file is polled once a second, and a pipe ends when its writer closes.
~~189. /etc/fstab~~ — `/etc/fstab` lists proc, sysfs, devpts, shm, cgroup2, and a tmpfs on `/run`. `mount -a` reads it: `noauto` is skipped, `bind` is a bind mount, other options are ignored, and a point that is already mounted is left alone. `/sbin/init` creates `/run` and runs `mount -a` before AdAstra. The kernel still mounts proc, sysfs, devpts, shm, and cgroup2 before userspace.
~~190. syslog redirection for adastra logging~~ — Flight's stream disposition `SYSLOG` is stagezero's `SYSLOG` stream: each read is one `syslog(3)` message prefixed with the process name. `virtio_net`, `network`, `telnetd`, and `ftpd` send stdout and stderr there and depend on `syslogd`, which still logs to stagezero so it does not write its own socket. Getty stays closed. `stdin` with `SYSLOG` is ignored.
191. journaling in ext4
~~192. strace~~ — `PTRACE_SYSCALL` (24) stops a traced process on the way into a system call and again after the return value is in x0, without waking a sibling blocked in another call. `/bin/strace` prints each finished call (`-p` attaches, `-f` follows forks, `-n` and `-t` bound the sample). It names the common Linux and DaveOS calls and prints the rest as `syscall_N`. A successful `execve` replaces the register frame before the exit stop, so that boundary is reported as an unfinished call, and the new program's loader can fault under the trace. Attaching to a process that is already running is the path that was checked
193.   use subspace for pipes.  Allow single publisher but multiple subscribers as an extension. 
~~194. su command~~ — `/bin/su` is setuid-root. `su [-] [-l] [-c command] [user]` runs the target user's shell (default root). `-`, `-l`, and `--login` clear the environment, move to the home directory, and pass a login argv[0]. A real uid of 0 is not asked for a password. Anyone else must match the target's `/etc/shadow` password; an empty field needs none, and `*` or `!` is refused. Supplementary groups come from `/etc/group`. There is no wheel group and no PAM.
~~195. libc libraries for all the architectures that davecc supports~~ — Rootfs `/lib` ships freestanding DaveCC archives (`libc6502.a`, `libc65c02.a`, `libcaarch64.a`, `libcarm.a`, `libcriscv.a`, `libcriscv32.a`, `libcx86.a`, `libcx86_64.a`, `libcpcode.a`, `libcxtensa.a`, `libcbpf.a`, `libcwasm32.a`) plus ESP32/BPF start objects and the BBC paged 6502 extras, so `cc -target 6502` finds `/lib/libc6502.a` without `DAVECC_LIB_DIR`.
~~196. make default rules~~ — `/bin/make` builds `.o` from `.c` / `.cc` / `.cpp` / `.C` / `.s` / `.S` when the source exists, with `$@` `$<` `$^` `$*` and built-in `CC`/`CXX`/`AS`.
~~197. davedb is pretty primitive.  Redesign in C++26.  Add command line editing.  Put it in its own directory.~~ — `/bin/davedb` is rebuilt in `user/davedb/` as C++26 layers: `image` (ELF and DaveCC DWARF), `target` (ptrace), `breakpoint`, `debugger`, `expr`, `terminal`/`history`/`line_editor`, `settings`, and `command`. Commands, `info`/`set`/`show` subcommands, settings and options are rows in constexpr tables that carry the name, aliases, argument kind (which drives Tab completion), usage and help, so `help`, `apropos`, unique-prefix matching and completion all read one table. The line editor has emacs keys, a kill ring, UTF-8, wrapped lines, history saved in `~/.davedb_history`, Ctrl-R search and Tab completion. `davedb PROG [ARGS]` loads a program and `run`/`start` launch it; `-p PID` attaches. It has breakpoints with conditions, ignore counts and command lists, `step`/`next`/`finish`/`until`/`advance`, expressions over variables, registers and memory, `display`, a pager, user aliases and `define`, `-x`/`-c` scripts and `~/.davedbrc`. `davedb --self-test` (also what the kernel smoke run starts) checks the image reader, the command table, the editor and a live session. `x/i` disassembles with DaveCC's aarch64 decoder (`c_compiler/disassembler`) and marks the stopped pc with `=>`. Not done: symbols of shared libraries, registers of threads other than the stopped one, watchpoints, core files.
~~198. split architecture-specific code in davedb into its own directory for portability.  In particular, register names and breakpoint instructions.  Also, make sure we can port it to x86_64 architecture where the ABI is different for calls, etc.~~ — `user/davedb/arch/` is the machine-specific layer. `Isa` names the registers, the breakpoint instruction and its size, the ELF machine, and the call ABI: where a call returns, which address in the call a return address names, whether an instruction is a return, and which instruction establishes the frame. `Isa::native()` is aarch64, which is what DaveOS ptrace returns (`user_pt_regs`, x30 as the link register, a 4-byte `brk #0`, `bl`/`blr` returning at pc+4). x86_64 is compiled in beside it: `int3` is one byte, a `call rel32` is five bytes so the return is at pc+5, an indirect `call` is `FF /2` with a ModRM length, there is no link register so the return address is at `[rsp]`, the frame is `mov %rsp, %rbp`, and the register numbers are the SysV DWARF numbers (rax 0, rdx 1, rcx 2, rbp 6, rsp 7, rip 16). The x86_64 register read does not index the aarch64 ptrace frame. `davedb --self-test` checks both.
~~199. Make a symbolic link to davedb called 'gdb' to pretend it's gdb.~~ — The root filesystem has `/bin/gdb` pointing at `davedb`, next to the `cc` link, so a program that runs `gdb` starts the debugger.
~~200. pidof command~~ — `/bin/pidof [-s] [-q] [-o omitpid[,…]] name…` lists PIDs whose `/proc/PID/status` Name matches. `-s` prints one PID, `-q` is silent (status only), `-o` skips listed PIDs (`%PPID` is the caller’s parent). Exit 0 if any match. Also fixed `/bin/grep`: unanchored BRE no longer required a full-line match, so `ps ax | grep dave` hits `davewm` / `dave-terminal`.
~~201. davewm is written in C style.  Redesign it in modern C++26.~~ — Split the monolithic C-style compositor into layered C++26 modules under `user/davewm/` (`Result`/`UniqueFd`, protocol, draw, framebuffer, window, input, server, compositor, main), matching `davedb` style while keeping Phaser wire behavior and AdAstra wiring.
~~202. redesign dave-terminal in C++26~~ — Split `/bin/dave-terminal` into layered C++26 modules under `user/dave-terminal/` (`Result`/`UniqueFd`, log, terminal VT grid/parser, session/pty+getty, app poll loop, main), matching davewm style while keeping escape handling and the 50ms davewm drain.
~~203. Graphical login then pre-authed terminals~~ — davewm shows a username/password panel (shadow/`crypt`); on success every dave-terminal runs `/sbin/login -f $DAVEWM_USER` instead of getty. Console getty unchanged.
~~204. Resize terminal windows~~ — davewm bottom-right grip; drag updates chrome live; on release sends `Resized`. dave-terminal snaps to 16px cells, rebuilds shm/`Terminal`, and `TIOCSWINSZ`.
~~205. Minimize + dock task icons~~ — Title-bar minimize hides the window (process kept); right-side dock icons restore it at the same x/y.
~~206. Default subspace slot count and slot size for pipes and unix sockets, plus a per-fd override.~~ — `/proc/sys/kernel/subspace_slots` and `subspace_slot_size`. `pipe_geometry` deletes the publisher and recreates it; a socket updates both directions.
~~207. /proc interface for subspace.~~ — `/proc/subspace/<name>` is one file per live channel. Slashes in the name become dots, and a leading slash is dropped. Each read shows the server's current slots, size, reliability, and counters.
~~208. Port the BBC sprite blit into the window manager icon bar.~~ — `user/davewm/sprite.cc` encodes 16×16 Mode 1 art the way the BBC games do (4 pixels per byte, column-major) and blits it into the dock. The start icon is a framed tile grid and the terminal icon is a screen with a prompt. Task icons use the terminal sprite.
~~209. Scroll bars with dragging and mouse-wheel scrolling in dave-terminal.~~ — The terminal keeps 500 lines of scrollback. The view stays put while the user is looking at older lines. A bar on the right of the grid tracks that view: drag the thumb, click the track to page, or roll the wheel. davewm forwards `REL_WHEEL` as button 4 or 5 and sends motion while the content button is held.
~~210. csh-like history in the shell.~~ — `!!` `!n` `!-n` `!str` `!?pat?` `!{str}` recall a line. Word selectors `!$` `!^` `!*` `!:n` `!:n-m` and `^old^new` pull pieces out. `:h` `:t` `:r` `:e` `:s` `:p` edit or print the recall. A missing event is not run. `history` numbers stay put when the 200-line list drops an old entry.
~~211. Copy and paste in dave-terminal.~~ — Drag the left button across the grid, including scrollback, to select. The cells invert and the text is copied when the button is released. Double-click selects a word and triple-click selects the line. A single click clears that highlight. Ctrl+Shift+C copies, Ctrl+Shift+X cuts the highlight, and Ctrl+Shift+V pastes. Middle or right click also pastes. davewm keeps one clipboard and gives it to every terminal, including one opened after the copy.
~~212. Use subspace for zero-copy in the window manager.~~ — davewm publishes native Phaser messages into `/davewm/events`. Every window subscribes, so one publish reaches all of them. Requests come back on `/davewm/requests`. The unix socket and the protobuf encode are gone.
~~213. There is a bug in the dave-terminal.  Running "find /" prints a lot of stuff then hangs and eventually continues.  Then it's really slow to respond to keystrokes.  This doesnt happen from the console.~~ — Each chunk is copied out of the shared buffer before the terminal draws the next one, so the screen scrolls instead of jumping to the end. davewm replies when the copy is done, and that window keeps taking keys.
~~214. Sprites should be a class in C++ not designed in C as they are today.~~ — `Sprite` expands a character grid to pixels, with a hot spot and a scale. Dock icons and the four pointers are instances of it. Transparent pixels are skipped and black stays opaque.
~~215. Add the ability to make the font bigger in a terminal using keys.  On a mac its command+ but that can't work, so do what xterm does.~~ — Shift+keypad plus and minus change the scale, and Ctrl+Shift+keypad plus shrinks it, which is what xterm does. Ctrl+Shift+= and Ctrl+Shift+- do the same on a keyboard without a pad. The cell count stays put and the window grows until it would pass the screen.
~~216. Use a nicer font for the dave-terminal. We dont need to go to anti-aliased fonts, but something a little nicer would be good.  Something like the font xterm uses if that's available.~~ — The grid is the public-domain X11 fixed 6x13 bitmap, drawn at its own pixels and doubled when the screen has room.
217. Although I hate it, I think we need to port python to daveos.  People will expect it to be there even though Aikido is a better language.  Let's port python in to the userland of daveos.  It will need to be built from davecc and any bugs in davecc it uncovers will need to be fixed.
218. We will need a java runtime environment in daveos.  Is there one we can get, like openjdk that can be built in davecc fixing any bugs in davecc it uncovers?
~~219. We are going to need a package installer for daveos.  Rather than invent something incompatible, lets use the debian package system with .deb files and dpkg command to manage them.  I'd like to be able to build packages outside daveos using davecc and install them in daveos to run there.~~ — `/bin/dpkg` installs, upgrades, and removes Debian 2.0 packages (`-i`, `-r`, `-l`, `-s`, `-L`). A package is an ar archive of `debian-binary`, `control.tar.gz`, and `data.tar.gz`. State lives in `/var/lib/dpkg/status` and `/var/lib/dpkg/info/<pkg>.list`. `tools/dpkg-deb.py --build DIR` packs a staged tree, and `--compile FILE --name PKG` compiles that file with davecc into `usr/bin/PKG` and packs the `.deb`. Architecture must be `arm64`, `aarch64`, or `all`.
220. Lets split the software development tools from daveos into an installable package rather then build them directly into the OS. This includes davecc and its associated tools and davedb. Python and java should also be installable packages and not built in.
~~221. We are going to need http client stuff, like wget and/or curl.  The issue will be the TLS stuff we need for https support.  Where can we get that.  This should be an installable package and not built in by default.  We might be able to use openssl but maybe that's too big?~~ — `/bin/curl` and `/bin/wget` share one HTTP/HTTPS client in the rootfs (also packed as `//packages/http:http_deb` under `/usr/bin`). HTTPS uses Mbed TLS 4.1.2 (`@mbedtls_src//:mbedtls`) for TLS 1.2 and TLS 1.3, verified against `/etc/ssl/certs/ca-certificates.crt` (and `/etc/ssl/cert.pem`). OpenSSL stays out of the image.
~~222. md5sum and shasum commands~~ — `/bin/md5sum` prints MD5 digests in the GNU layout (two spaces for text, a star for `-b`) and `-c` checks them. `/bin/shasum` does the same for SHA-1 (the default), SHA-224, SHA-256, SHA-384, and SHA-512 via `-a`. Both read stdin when given no file or `-`, and `--quiet` / `--status` match the usual check-mode exits.
~~223. disk partition management.~~ — Raw block open works for `/dev/vda` and `/dev/ramdisk`. DOS/MBR rescans (`BLKRRPART`) create `/dev/vda1`…`/dev/vda4` and `/dev/ramdisk1`… as `PartitionView` slices. `/bin/fdisk -l` lists a table and `fdisk --new` writes one Linux primary and rescans. Mount of non-root block nodes is wired through the same path. `/bin/demo/part_demo` is in smoke.
~~224. USB storage support~~ — `usb_storage.ko` opens the first USB mass-storage device over built-in xHCI (BOT/SCSI) and publishes `/dev/sda`. `BLKRRPART` creates `/dev/sda1`…`sda4`. QEMU attaches a 16 MiB removable `usb-storage` image. `/bin/demo/usb_demo` loads the module, partitions, reads and writes a partition, and unloads.
~~225. ncurses support (with different name, not a port)~~ — Curio is a curses and panel library written in C++ (`user/lib/curio`). The C calls match curses (`initscr`, windows, color, keypad, refresh) and panels (`new_panel`, `update_panels`). Headers are `/usr/include/curses.h`, `ncurses.h`, and `panel.h`. `/lib/libcurses.a` is the archive. `/bin/curio_demo` checks cells, a box, a window, and a panel. It is not ncurses and shares none of that source.
~~226. AdAstra's fido text ui built in daveos and running in on the console or in a dave-terminal~~ — `/bin/fido` is AdAstra's flight dynamics console, linked against Curio. On DaveOS the screen minimum is 36 rows by 80 columns so it fits a dave-terminal. Smoke sets the console to 40x80, runs it, and the guest draws FDO Console: subsystems, running processes, subspace channels, alarms, and the log.
~~227. ipv4 and ipv6 are written in C, not C++.  Redesign them in safe C++26.~~ — Addresses and MACs are `Addr4`, `Addr6`, and `Mac`. Frames are read and written through bounds-checked views, and each stack is a class. Checksums, ARP, neighbor discovery, fragmentation, and the syscall, UDP, and TCP entry points are unchanged. Out-of-line methods of a class in an unnamed namespace now get internal linkage in DaveCC, so the two stacks can both be named `Stack`.
~~228. fido is really slow and redraws a lot. Optimize it and make it run better in dave-terminal~~ — Retro table windows erase then paint once (no blank mid-draw `doupdate`). A clear leaves the terminal blank, and Curio sends only the cells that differ, using erase-to-end-of-line for a blank tail. Fido's subspace ager only rebuilds when a channel ages out.
~~229. we seem to reuse process ids eagerly.  This isn't good and isn't how other unixes work.  Lets not do that and prefer new ids rather than recycle the lowest number pid.  This would be a big source of bugs in any ported code~~ — A new process gets the next id after the last one handed out. A freed id is used again only after the allocator wraps past pid_max. The id stays reserved from allocation until the process is reaped, so a fork that fails does not leave it for the next fork to take.
~~230. Pinned physical memory buffers for use with DMA.  Like QNX pmem or the qualcomm buffers used for camera images.  I think these are contiguous physical pages with a handle to refer to them.  They can be allocated and freed from userland or from the kernel~~ — `pmem_create` returns an fd for physically contiguous pinned pages (`PageUse::Dma`). `mmap(MAP_SHARED)` maps them, `pmem_info` reports the base phys address and size, and `pmem_sync` cleans or invalidates the D-cache for DMA. Close and munmap free the buffer. Kernel code uses `PmemBuf::create` the same way. `/bin/pmem_demo` is in smoke.
~~231. Add realtime signals above 31~~ — Signals 32..64 (`SIGRTMIN`..`SIGRTMAX`) use a per-signal queue (not coalesced). `kill` and `sigqueue` append; `sigtimedwait` / delivery take FIFO. Signal 31 stays reserved for mq `SIGEV_THREAD`; 64 for timer `SIGEV_THREAD`.
~~232. Add timer_create(SIGEV_THREAD)~~ — Libc rewrites `SIGEV_THREAD` to a blocked signal-64 waiter (like `mq_notify`) and runs the notify function on a detached thread. The kernel still rejects raw `SIGEV_THREAD`.
~~233. Add ITIMER_VIRTUAL/ITIMER_PROF~~ — Scheduler ticks charge user time (`ITIMER_VIRTUAL` / `SIGVTALRM`) and user+system time (`ITIMER_PROF` / `SIGPROF`). `thread_demo` `check_183` covers RT queues, `SIGEV_THREAD`, and both itimers.
~~234. Add pthread cleanup handlers~~ — `pthread_cleanup_push` / `pthread_cleanup_pop` stack a handler in the caller's frame. Handlers run LIFO on `pthread_exit`, on return from the start routine, and on deferred cancellation, and `pop(0)` drops one without running it. A handler that calls `pthread_exit` still runs the handlers stacked under it. They run before thread-specific destructors. `thread_demo` `check_234` covers exit, return, pop, cancel, and re-exit.
~~235. Complete std::thread (item 54) and fuller clone/clone3 (item 73)~~ — `std::thread` and `std::jthread` run in `thread_cxx` (join, move, detach, stop, `hardware_concurrency`). A process `clone` stores the low byte as the parent's death signal (`0` sends none) and honors `CLONE_CHILD_SETTID` / `CLONE_CHILD_CLEARTID`. libc `clone()` runs a function on the child stack. `clone_demo` checks the tid word, `SIGUSR1`, and that call. Still open on item 73: `CLONE_VFORK`, share flags without `CLONE_THREAD`, namespaces, `clone3` `set_tid`.
236. aio cancel / lio_listio notification are incomplete
237. AF_INET SOCK_SEQPACKET unsupported (Unix seqpacket works)
238. F_NOTIFY / file leases still later
239. Dynamic linker: no lazy bind, IFUNC, symbol versions, or copy relocs; dlclose leaves deps mapped (187a); .so init/fini polish (33)
240. Remove davefs 28-byte name limit
241. Console still not full canonical/echo; ~~no baud rate~~ — PL011 baud is programmed from `BOARD_UART_CLK_HZ` (default 115200); `TCSETS` / `stty 115200` apply `c_ospeed`. Canonical/echo on the console remain userspace.
242. DNS resolver is thin (no search list, TCP fallback, or CNAME)
~~243. Look for limitations in the size of programs and libraries and remove them~~ — Streamed ET_EXEC (>1 MiB) and userland-loaded DSOs no longer need a second full-file kernel copy for the DynLoad link map. Compact ehdr+phdrs stay in the kernel; `.dynsym` / `.dynstr` / `.gnu.hash` are copied from the already-mapped user address space with no fixed MiB ceiling (heap OOM is the only limit). That restores `dlsym(RTLD_DEFAULT)` for large mains such as `/bin/aikido` (~3.5 MiB) and `/bin/adastra` (~53 MiB, ~8 MiB dynsym). `register_mapped_dso` no longer slurps whole libraries.
244. curio on a console with a white background doesn't clear to black like ncurses does.
~~245. Per-process fd ceiling.~~ — Soft `RLIMIT_NOFILE` stays 1024. The boot hard limit and `nr_open` stay 65536. `DAVEOS_NR_OPEN_MAX` is 1048576, so `/proc/sys/fs/nr_open` (and `DAVEOS_LIMIT_NR_OPEN`) can be raised that far and a process can then raise its hard limit to match. There is no global `file-max`.
~~246. `select` only covers fds 0..1023…~~ — `select` / `FD_SETSIZE` stay at 1024. `poll` is bounded by soft `RLIMIT_NOFILE` (and allocation), with no 4096 nfds cap. `epoll_wait` accepts up to `INT_MAX / sizeof(epoll_event)` events; the interest list was already uncapped.
~~247. Passing fds through a pipe (`SCM_RIGHTS`) queues at most 64…~~ — `PIPE_FD_QUEUE` is 253 (Linux `SCM_MAX_FD`): in-flight pipe queue, one subspace rights message, and one `sendmsg` cmsg. More than 253 fds in a cmsg is `EINVAL`.
~~248. `pid_max`, `threads_max`, and `kMaxCpus`~~ — `pid_max` defaults to 32768. `threads_max` budgets an eighth of RAM in kernel stacks, with a floor of 16384. Both cap at 4194304. Thread control blocks are allocated on demand. `RLIMIT_NPROC` starts at half `threads_max`. GICv3 uses hardware affinities for up to 32 CPUs; GICv2 stops at 8.
~~249. User virtual memory stops at 4 GiB…~~ — User VA is a single 48-bit half (`T0SZ=16`, 4-level tables, `USER_STACK_TOP` / `USER_VA_MAX` = `1<<48`). The separate brk (~128 MiB), DSO (256 MiB), and mmap (512 MiB) windows are gone: `brk` grows until the next mapping or the stack reservation, and `mmap` / DynLoad / `ld-daveos` search free holes below the stack. Main stack stays 8 MiB; worker stacks stay 256 KiB. Fixed ELF / sigtramp / vDSO bases are unchanged.
~~250. Each signal keeps 8 queued values…~~ — Queued signals are per-signal linked FIFOs with no per-signal cap of 8. `RLIMIT_SIGPENDING` (id 9) defaults to `threads_max/2` and limits the uid-wide sum of pending queued values plus live POSIX timers. Timer ceiling is 32767 per process; each `timer_create` charges one slot. Classic `kill` still coalesces with a pending bit only (no charge).
~~251. Subspace sizes in `kernel/subspace/shm_layout.h` were too small for pipes and the other channels on one server.~~ — The shared control block matches upstream: 1024 channels, 1024 slot owners, 341 buffers, and 1023 virtual channel ids. One RPC returns at most 253 fds (Linux `SCM_MAX_FD`). Channel names stay 64 bytes. Slot count is still chosen when the channel is created (pipes allow 1..1024 slots and a slot of 64 bytes..1 MiB).
~~252. Socket and datagram size caps~~ — Pipe sizes stay at 64 KiB / 1 MiB. Listen backlog and `SOMAXCONN` are 4096. Unix datagrams max out at 212992 bytes with a 256 KiB byte budget and a growable abstract-name table. UDP IPv4/IPv6 payloads go to 65507 with the same 256 KiB receive budget; IPv4 fragments large datagrams. TCP receive buffers default to 64 KiB and grow to 4 MiB via `SO_RCVBUF`.
~~253. Path / mount / ramfs / davefs / exec size caps~~ — Path length, component length, and the 40-symlink walk stay. The mount table grows until memory runs out. Ramfs regular files have no 16 MiB ceiling; growth is charged against free RAM (with a small free-page reserve). davefs DAF2 drops the 65536-inode clamp (table sized to the volume) and maps files with quadruple indirect up to the `uint32_t` size / volume. `exec` keeps 128 KiB per string, drops the 1024 argc/envc caps, and raises the combined argv+env budget to 2 MiB (`_SC_ARG_MAX`).
254. Use subspace zero-copy buffers for UDP and TCP.  Like we did for Unix sockets and pipes, allow a zero copy mode for both TCP and UDP.  The idea is to allow the buffer to be allocated from subspace, filled in by the user and then DMAed to the NIC without a copy.
~~255. Raspberry Pi 4 SD boot (U-Boot + serial @ 115200)~~ — `plat/rpi4`, PL011 console at 115200, BCM2711 SDHCI root on MBR partition 2, U-Boot `firmware/u-boot-rpi4.bin`, and `bazel build //:rpi4_sd_img` → `daveos-rpi4.img`. Flash/serial howto in `docs/rpi4.md`. No HDMI.
~~256. Start a naming scheme for the versions of daveos.  Choose stars, starting with the closest and moving outwards (don't count the sun).  I believe the first is Proxima Centauri~~ — Versions are stars, nearest first. The Sun is not a version. Brown dwarfs are skipped; white dwarfs stay. `kDaveosRelease` in `kernel/kern/version.h` selects the row, and the next version is the next row (Rigil Kentaurus, then Toliman, Barnard's Star, …). This release is Proxima Centauri: `uname -r` and `/proc/sys/kernel/osrelease` print that name, `/proc/sys/kernel/version` prints `#1`, and the boot line is `Hello from DaveOS Proxima Centauri`.
~~257. Pi AdAstra SD load time + onboard Wi-Fi~~ — EMMC2 4-bit/50 MHz + ADMA2 (when caps allow) and 64 KiB streamed ELF reads. CYW43455 on mmcnr SDIO (`wlan0`), firmware in `/lib/firmware/brcm/`, WPA2-PSK via `/etc/wifi.conf` and `/sbin/wifi`, FlightDirector DHCP on eth0 then wlan0. See `docs/rpi4.md`.
258. Respberry Pi reboot doesn't work
~~259. Shell script with #!/bin/sh doesn't work~~ — `Process::exec` follows `#!` like Linux binfmt_script (interpreter + optional arg + script path).
~~260. loadable GPIO driver with userland API in C++ and C~~ — `gpio.ko` publishes `/dev/gpiochip0` (BCM2711 on Pi 4, soft chip on QEMU). `daveos::Gpio` in `user/lib/gpio/gpio.h`, C API in `user/lib/gpio/daveos_gpio.h`.
~~261. loadable i2c driver with userland API in C++ and C~~ — `i2c.ko` publishes `/dev/i2c-1` (BCM2711 BSC1 on Pi 4, EEPROM at 0x50 on QEMU). `daveos::I2c` in `user/lib/i2c/i2c.h`, C API in `user/lib/i2c/daveos_i2c.h`.
~~262. loadable spi driver with userland API in C++ and C~~ — `spi.ko` publishes `/dev/spidev0.0` (BCM2711 SPI0 on Pi 4, MOSI-to-MISO loopback on QEMU). `daveos::Spi` in `user/lib/spi/spi.h`, C API in `user/lib/spi/daveos_spi.h`.
~~263. memfd_create, memfd_secret, etc.~~ — `memfd_create` is an unlinked file with Linux seals (`F_ADD_SEALS` / `F_GET_SEALS`, including `F_SEAL_EXEC`). `memfd_secret` frames are removed from the kernel direct map. `execveat(AT_EMPTY_PATH)` runs a memfd.
~~264. Implement PAN, hardware if available, software if not~~ — EL1 cannot load or store an EL0-accessible page. FEAT_PAN (`ID_AA64MMFR1_EL1.PAN`) sets `PSTATE.PAN` and clears `SCTLR_EL1.SPAN`, and a kernel return puts the PAN bit back in SPSR. Cortex-A72 and other v8.0 CPUs use software PAN: user leaves are non-global, TTBR0 in the kernel is an empty root (ASID 0), and the process root (ASID 1) is installed only on the return to EL0. Copies still go through the privileged direct map. Boot prints `pan: hardware` or `pan: software`, then `pan: ok` after a kernel load of a user page faults while the same frame still reads back through the kernel map. `/proc/cpuinfo` lists `pan` in either mode.
~~265. Convert the i2c, gpio and spi code to c++ classes with a C API on top of them.~~ — `daveos::Gpio`, `daveos::I2c`, and `daveos::Spi` own the device. `daveos_gpio_*`, `daveos_i2c_*`, and `daveos_spi_*` allocate one of those objects. The shared libraries are still `libgpio.so`, `libi2c.so`, and `libspi.so`.
~~266. dmabuf support~~ — `/dev/dma_heap/system` takes `DMA_HEAP_IOCTL_ALLOC` and returns a dma-buf fd for a contiguous pinned buffer (the same pages as pmem, so `pmem_info` still reports the bus address). The fd is `mmap(MAP_SHARED)` only, `lseek(SEEK_END)` is the page-rounded size, and `DMA_BUF_IOCTL_SYNC` invalidates on `START|READ` and cleans on `END|WRITE`. A read-only fd rejects `PROT_WRITE`. `/proc/self/fd` reads `anon_inode:[dmabuf]`. The descriptor is an ordinary file, so it passes through `SCM_RIGHTS`. `dmabuf_demo` covers alloc, map, sync, fork share, and close.
267. POSIX.1b realtime extensions. Most of the calls are already in the kernel and libc: realtime signals 32..64 with `sigqueue` / `sigtimedwait` (231, 183); POSIX message queues (171); unnamed and named semaphores, including `sem_timedwait` and process-shared counts (171); `shm_open` (17); `mlock` / `mlockall` (57); `fsync` / `fdatasync` / `msync` (182, 178); `aio_read` / `aio_write` / `aio_error` / `aio_return` / `aio_suspend` / `aio_cancel` / `lio_listio` (171, 186, 236); `SCHED_FIFO` / `SCHED_RR`, `sched_yield`, `sched_setscheduler` (165); `clock_gettime` / `clock_getres` / `nanosleep` and the `timer_create` family (27, 183, 232, 233); `posix_spawn` (51); pthread barriers, spin locks, and rwlocks. `sysconf` still returns -1 for `_SC_REALTIME_SIGNALS`, `_SC_MESSAGE_PASSING`, `_SC_SEMAPHORES`, `_SC_MEMLOCK`, `_SC_MEMLOCK_RANGE`, `_SC_ASYNCHRONOUS_IO`, `_SC_PRIORITIZED_IO`, `_SC_SYNCHRONIZED_IO`, `_SC_FSYNC`, and `_SC_SPAWN`, and `_SC_RTSIG_MAX` is 0. Still missing: `clock_nanosleep`, `timer_getoverrun`; `sched_setparam`, `sched_get_priority_min` / `sched_get_priority_max`, `sched_rr_get_interval`; `aio_fsync` and `aio_reqprio`; `O_SYNC` / `O_DSYNC` / `O_RSYNC`. (`clock_settime` / `settimeofday` are item 268.) Finish those, report the options that already work (including `_SC_TIMEOUTS`, `_SC_BARRIERS`, `_SC_SPIN_LOCKS`, and a real `_SC_RTSIG_MAX`), and close the aio gaps in item 236. `SCHED_SPORADIC` and typed memory objects can wait.
~~268. ntp support~~ — `clock_settime(CLOCK_REALTIME)` and `settimeofday` step the wall-clock offset (root only; vDSO updated). `/sbin/ntpdate` is an SNTP client (RFC 4330): UDP/123, round-trip offset, servers from the command line or `/etc/ntp.conf` (default `pool.ntp.org`). `-q` queries without setting. The `network` subsystem runs `/sbin/ntpdate -s --retry N --stay` as a static process so a miss cannot break the subsystem and `flight stop network` still works.
~~269. sshd and ssh commands~~ — Dropbear 2026.95 (`@dropbear_src`) multi binary as `/sbin/sshd`, `/sbin/dropbear`, `/sbin/dropbearkey`, `/bin/ssh`, `/bin/dbclient` (bundled LibTomCrypt/LTM, no OpenSSL). Flight `core/sshd.pb.txt` autostarts on QEMU and Pi (`-F -E -R`); QEMU hostfwd `tcp::2222-:22`.
~~270. proper vim port to replace the primitive stevie port.~~ — Vim 9.2 as `/bin/vim` and `/bin/vi`, with runtime under `/usr/share/vim/vim92` and `/usr/share/vim/vimrc`.
~~271. Add a subspacedump command to dump the contents of any channel.  If the channel is a known format, like /subspace/ChannelDirectory or /subspace/Statistics, print it in a human-readable format.  Otherwise print it in hex like "hexdump -C" would do.~~ — `/bin/subspacedump [-C] [-n N] [channel…]` joins as an unreliable subscriber, which is seeded with every message currently in the ring, walks them with `kReadNext`, and dumps every one. `-n N` keeps only the N newest. With no channel it lists `/proc/subspace`. `/subspace/ChannelDirectory` and `/subspace/Statistics` print as tables; every other payload (and `-C`) is `hexdump -C`. A channel with no published message dumps as empty hex. A `/proc/subspace` dotted name is accepted.
~~272. keyboard autorepeat doesn't work in dave-terminal.~~ — xHCI keeps the last held usage and `poll_thread` re-emits after 400 ms, then every 40 ms. HID `SetIdle(0)` only reports on change, so held keys never came back through `process_report`.
~~273. Scroll wheel on the mouse doesn't work in dave-terminal~~ — Boot-protocol mouse reports are 3 bytes and have no wheel. Pointers now use report protocol; short-packet length is honored so a stale byte is not treated as a notch; dave-terminal still maps buttons 4/5 to scrollback.
~~274. rearrange the subsystem graph for flight so that sshd doesn't depend on network.  That will prevent the restart of dhcp, wifi, etc.~~ — `core/sshd.pb.txt` depends only on `syslogd`. `flight stop network` / `start network` no longer restart sshd.
~~275. bash-like command completion ability for commands.  Implement completion for subspacedump command first to complete the subspace channel names.~~ — `/bin/sh` has a `complete` builtin (`-C` command, `-F` function, `-W` word list, `-p`, `-r`). Tab uses the spec for the current command and still completes commands and files otherwise. Interactive shells install `complete -C 'subspacedump --complete' subspacedump`; Tab then offers live `/proc/subspace` names as `/pipe/2`, `pipe.2`, or `/proc/subspace/pipe.2`.
~~276. Pull wget and curl into the file system instead of making them loadable packages.  We will need them in order to load packages.~~ — `/bin/curl` and `/bin/wget` ship in the rootfs, so they are on the default PATH. `//packages/http:http_deb` still builds the `http-client` package with the same binaries under `/usr/bin`. An unbound IPv4 TCP socket now takes its source address from the outgoing interface, so the checksum matches the packet that leaves the NIC.
~~277. Fix the DAVEOS_MAX_THREADS_DEFAULT warning when building daveos~~ — kernel and libc both define `DAVEOS_THREADS_MAX_DEFAULT`. The libc line carried a trailing comment, so a kernel compile that included both headers warned about the redefinition. Both headers now use the same definition and skip it when the macro is already set.
278. add the co library into /lib from github.com/dallison/co
279. add the cpp_toolbelt library into /lib, from github.com/dallison/cpp_toolbelt
280. 1wire driver written in C++26 with a C interface on top
281. nc command
282. possible shader support for video pipelines.  Maybe not worth it.
~~283. in dropbear there are definitions of functions that should be in libc.  Things like daemon, basename, dirname, etc.  Put these in libc instead of providing dropbear specific versions (/Users/dallison/daveos/user/dropbear/daveos_compat.c).  Then drop the dropbear-specific functions for the ones in libc.~~ — libc now provides `daemon`, `basename` / `dirname`, `explicit_bzero`, `setresuid` / `setresgid`, `initgroups`, and `getusershell` / `setusershell` / `endusershell`. The kernel implements Linux `setresuid` / `setresgid` (`-1` leaves that id unchanged). Dropbear links those symbols from `libcdaveos.so`; `daveos_compat.c` and the Dropbear `libgen.h` stub are gone. `thread_demo` `check_283` covers the new calls.
284. Optimize boot time.  Move as much out of the kernel boot critical path as possible.  We probably don't need USB support that early. Maybe other things too.  Remove as many timeouts as we can. The idea is to get to the login prompt within a couple of seconds.  Remove the 3 second timeout from the u-boot bootup on the pi.
285. Run Doom on the pi port of daveos
286. Maybe provide a direct map to the GPU frame buffer for rendering graphic for games
~~287. In the /etc/flight directory, instead of running a oneshot process to launch things like dhcp (network.pb.txt), use real static processes.  For the ntpdate loop, put that into another program or shell script that can be run from stagezero directly rather than the shell loop in the config file.  I'd rather have no shell invocations in the stagezero config if possible.~~ — QEMU `network` runs `/sbin/dhcp --stay --slirp-fallback virtio-net0` and `/sbin/ntpdate -s --retry 15 --stay`. Pi `network` runs the same ntpdate with `--retry 30`. HDMI, davewm, and fbterm no longer wrap `/bin/sh`. On QEMU without `daveos.hdmi=`, `hdmi.ko` loads and skips `/dev/fb0`; davewm waits. StageZero configs have no shell invocations.
288. PCM audio for the PI audio device and hdmi. Practical order:
   1. Shared PCM device and ring buffer (`/dev/pcm0` or similar). Doom and
      other programs only open that device and write samples.
   2. Pi 4 analog jack: take PWM1 from firmware if needed, GPIO 40/41,
      PWM clock and FIFO, BCM DMA. Pi 5 has no analog jack.
   3. HDMI audio (MAI + infoframes) after HDMI0 is either safely shared
      with firmware or fully owned by DaveOS. Do not start with VCHIQ.
~~289. Curio horizontal and vertical line glyphs.  Also corners and crosses.  Fido uses these when drawing the outlines for the panels.~~ — Curio paints ACS box drawing with SO/SI (`q`/`x` lines, `jklm` corners, `tuvwn` tees and crosses). dave-terminal and fbterm draw those glyphs so Fido panel outlines are continuous lines. Smoke `curio_demo` drew a VT100 box and `fido_check` saw ACS outlines around `/fido_probe`.
290. Port bbc micro emulator to daveos and run on the pi
291. How close is davewm to supporting X11?  Can we add an X11 shim on top of it so that we can port X11 client code to run on it?
~~292. Extend dave-terminal to be a full VT100 and add some common xterm extensions like alternate screen, 256 colors, bold/underline, function keys, etc.  We don't need full xterm functionality, just the ones that would be missed in a regular program~~ — dave-terminal now implements VT100 scroll regions, insert/delete, tabs, origin/wrap, and the usual xterm extras: alternate screen, 256-colour SGR, bold/underline/inverse, DECTCEM, DA/DSR, and bracketed paste. Sessions set `TERM=xterm-256color`, login keeps that value, and the USB keyboard emits xterm Home/End/Insert/Delete/Page/F-key sequences. `/bin/vt_check` passed the parser cases; an HDMI dave-terminal showed 256-colour bold underline, inverse, and 16-colour green, and Home edited the line.
293. termcap support in daveos and libc
294. pop-up menus in davewm.  For the dave-terminal, add one that allows copy, paste
~~295. There is no indication of a cursor in the login window.  Show a flashing vertical text-entry cursor in the username and password fields and move it while typing~~ — davewm draws a 2×20 white caret in the focused login field and blinks it every 530 ms. Typing or clicking a field restarts the blink so the bar stays visible as it moves. An HDMI login window showed the caret in the empty username field, after `root`, and in the password field after Tab.
~~296. Add a userland program to display kernel performance statistics.  I am interested in accounting information such as context switch counters, interupt counters, page faults, cache misses, all the usual stuff we would need to diagnose kernel performance issues.~~ — `/bin/kstat` prints `/proc/kstat`: context switches, per-IRQ and total interrupt counts, IPIs, page faults, TLB shootdowns, ext4 cache hits/misses, PMU cycles and cache/TLB refills, plus syscall and block I/O accounting. `kstat -r` resets the diagnostic counters; `-i`/`-d` show interval deltas and rates. On QEMU, `kstat` reported ctxt, IRQs, faults, and cache hits/misses; TCG with icount also advanced the retired-instruction counter.
~~297. kstat is a C program, convert it to a nice C++26 program with classes, smart pointers and modern C++26 features such as constexpr, constinit, STL classes, etc.~~ — `/bin/kstat` is a C++26 program built around `Kstat`, `Snap`, and `KstatFile`. File descriptors are owned by `std::unique_ptr` with a close deleter, the previous sample is a `std::unique_ptr<Snap>`, parsing uses `std::from_chars`, `std::expected`, `std::span`, and a `constexpr` field table, and the `/proc/kstat` path is `constinit`. On QEMU, `kstat` and `kstat -d -i 1 -n 2` printed the same snapshot and delta layout as before.
298. BPF support. DaveCC already compiles `-target bpf`. Practical order:
   1. Port the DaveCC BPF interpreter so BPF binaries can run in DaveOS
      userspace.
   2. Add a kernel interpreter with bounded execution and checked memory.
   3. Add `bpf(PROG_LOAD)` plus one attach point, for example a socket
      filter or syscall trace.
   4. Add maps (array, hash) and a few helpers.
   5. Add a verifier before unprivileged load is allowed.
   6. Add more attach points only after that path works. A JIT is optional.
299. tcpdump support
300. 
