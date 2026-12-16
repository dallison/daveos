# Scheduler, threads, and processes

DaveOS has one CPU. The scheduler runs threads. A process is the
container those threads share: an address space, a file-descriptor table,
credentials, and a pid. Every live process has at least one thread. A
thread with no process is a kernel thread and never enters EL0.

The scheduler is fixed-priority and preemptive. Priority 0 is the
highest, 63 is the idle thread. There is no time slice. A thread keeps
the CPU until it blocks, sleeps, or yields, or until the timer IRQ finds
a strictly higher-priority thread already queued. Waking a higher-priority
thread from a syscall does not switch immediately; the running thread
continues until it blocks or the next tick. The timer is 100 Hz
(`SCHED_HZ` in `kernel/time/timer.cc`). Two threads at the same priority do
not rotate on that tick.

## Threads

The scheduler allocates `Thread` control blocks on demand and recycles them
on a free list. Only the pointer table grows with `threads-max`; resizing
never moves a live thread. The boot limit is RAM divided by eight kernel
stacks, with a floor of 16384 and cap of 4194304. `DAVEOS_SYS_SYSLIMIT`
can lower it only if all higher slots are free. Slot 0 is handed out first.
Each CPU's idle thread lives outside the pool with id `0xffffffff` and
priority 63.

Each TCB holds the kernel stack pointer (`sp`, a `TrapFrame`), the
effective priority, the state, and, for a user thread, the user stack
pointer, `TPIDR_EL0`, and a back-pointer to its process.

| State | Meaning |
| --- | --- |
| `UNUSED` | Free slot, or a detached thread that has finished exiting |
| `READY` | On a per-priority FIFO queue |
| `RUNNING` | `scheduler.current`. At most one |
| `SLEEPING` | Waiting for a tick (`wake_tick`), ordered in a `multimap` |
| `WAITING` | Parked on a mutex, futex, waitpid, I/O, or a cgroup hold |
| `DEAD` | Exited user thread whose TCB is kept until it is reaped or detached |

Ready threads sit on 64 FIFO queues, one per priority, with a bitmask so
the highest occupied priority is one `ctz`. `make_ready` pushes at the
tail. `ready_pop_highest` pops the head of the best queue.

### What a switch saves

`switch_to` runs on every real context switch (`kernel/sched/sched.cc`). If
the outgoing thread belongs to a live process, its user `SP` and
`TPIDR_EL0` are read into the TCB. The incoming thread is marked
`RUNNING`. If it has a live process, that process becomes
`Process::current`, its address space is installed in `TTBR0`, and its
user `SP` and TLS are restored. A kernel thread, or the idle thread,
clears `Process::current` and points `TTBR0` at the empty kernel L1.
The switch counts as one context switch in `/proc/stat`.

The trap frame itself lives on the thread's kernel stack. Returning
from the switch restores that frame, so `x0`–`x30`, `ELR`, and `SPSR`
are per thread. A waker that finished an I/O wait writes the result
into `block_result`; the next time the thread is chosen, that value is
copied into `x0` of its trap frame.

### When the scheduler runs

Three entries, all with interrupts masked:

* **Timer IRQ** (`from_irq`). The current trap frame is saved. If this
  thread is still `RUNNING` and no ready thread has a strictly better
  priority, it keeps the CPU (`choose_next`). Otherwise it is queued at
  the tail of its priority and the best ready thread runs. A thread
  already marked `DEAD` or `UNUSED`, or held by its cgroup, is not put
  back on a ready queue.
* **Yield** (`sched_yield`, and `delay(0)`). The current thread is
  queued at the tail and the best ready thread runs. Yielding to a
  thread of the same priority rotates the FIFO.
* **Block** (`thread_block` / `block_switch`). The current thread must
  already be `SLEEPING` or `WAITING`. The best ready thread runs. If a
  waker already moved it back to `READY` before the block completed, it
  stays on the CPU and the syscall returns.

`delay(n)` and `sleep_current` set `wake_tick = ticks + n` and enter
`SLEEPING`. `on_tick` increments `ticks` and wakes every sleeper whose
tick has arrived. One tick is 10 ms. `Scheduler::start` is the idle
loop: if anyone is ready it yields, otherwise it waits for an interrupt.

A frozen cgroup, or one that has used its CPU quota, makes
`CgroupCtl::blocks` true. `make_ready` and the timer path then leave the
thread `WAITING` with `cg_hold` set instead of putting it on a queue.
`wake` does the same. The thread runs again only when a later wake finds
the cgroup no longer blocking.

### Priority

`base_priority` is the configured priority. `priority` is the effective
one, and it is the ready-queue key. A mutex with priority inheritance
may raise the effective priority (lower the number) while the lock is
held; `reprioritize` moves a `READY` thread between queues.
`setpriority` walks every thread of the process and installs the new
base, keeping an inheritance boost when it is stronger than the new
base.

User threads take `PROC_USER_PRIO + nice`, which is `32 + nice`. Nice
runs from −20 to 19, so the resulting priorities are 12 through 51.
Nice 0 is 32. Lowering the nice value (raising priority) requires
effective uid 0. `getpriority` returns the Linux form, `20 - nice`.

Kernel threads are created at whatever priority the caller passes,
normally in 1..20 (`init`, the Subspace server, the priority-inheritance
demos). A nice −20 user thread sits at 12, so it outranks a kernel
thread whose priority number is 13 or higher, and loses to one at 11 or
lower. Idle is 63 and runs only when every queue is empty.

CPU time is accounted on the same 100 Hz tick. An EL0 interrupt charges
`uticks` and `/proc/stat` user time. An EL1 interrupt, or any tick on a
kernel thread, charges `sticks` and system time. The idle thread charges
idle. Load averages are the Linux 1/5/15-minute decay, sampled every
5 seconds (500 ticks) from the number of runnable threads.

### Kernel threads

`Scheduler::create` allocates a TCB, builds a trap frame on a
caller-provided stack, and marks it ready. `ELR` is the entry function,
`x0` is the argument, `x30` is `thread_exit`, and `SPSR` is EL1h with
IRQs enabled. `proc` stays null, so a switch to it drops the user
address space. The stack is not the 64 KiB `malloc` stack used by user
threads; the creator owns it. `thread_exit` marks the TCB unused and
blocks, which is how a kernel thread ends.

## Processes

A process is a `Process` in a table indexed by pid
(`kernel/proc/process.h`). Pid `N` lives at slot `N - 1`. The table grows
as pids are used. The live ceiling starts at `PROC_MAX_DEFAULT` (32768)
and can rise to `PROC_CAP` (4194304). `Process::current` is the process whose
address space is in `TTBR0`, or null while a kernel thread runs.

What belongs to the process, and is therefore shared by every one of
its threads:

| Shared | Where |
| --- | --- |
| Address space | `AddrSpace as` (`TTBR0` L1, VMAs, brk, mmap bump) |
| File descriptors, cwd | `FdTable fds` |
| Credentials | real/effective/saved uid and gid, groups, capabilities |
| Signal handlers, signal mask, pending set | `sig_handler`, `sig_mask`, `sig_pending` |
| Resource limits, nice, cgroup | `rlimits`, `nice_`, `cg_` |
| Session, process group, controlling tty | `sid_`, `pgid_`, `ctty_rdev_` |
| Identity and tree | `id`, `parent`, `children` |
| Exec image name | `name` (16 bytes), `exe_path_`, `cmdline_`, `environ_` |

The signal mask is process-wide. One thread's `sigprocmask` changes the
mask seen by its siblings.

What belongs to the thread:

| Per thread | Where |
| --- | --- |
| Kernel stack and saved registers | `kstack`, `sp` |
| User stack pointer and TLS register | `user_sp`, `user_tls` |
| Tid | `tid` |
| Join state, exit code | `uflags`, `joiner`, `exit_code` |
| Alternate signal stack | `sig_ss_sp`, `sig_ss_size`, `sig_ss_flags` |
| Futex / `ADDR_WAIT` parking | `addr_wait_addr` |
| `CLONE_CHILD_CLEARTID` word | `clear_tid_uaddr` |
| Scheduler state and CPU time | `state`, `priority`, `uticks`, `sticks` |

Threads of one process are an intrusive list on `Process::threads`.
`live_threads` counts those that have not exited. `Process::thread`
is the main thread, the one created with the process.

Tids follow Linux for the initial thread and then go local. The main
thread's tid equals the pid, so `gettid` and `getpid` match until
another thread is created. Further threads take `next_tid`, skipping 0
and the pid. `gettid` returns `Thread::tid`.

`RLIMIT_NPROC` counts tasks per real uid, including threads and unreaped
zombies. Both limits start at half `threads-max`; the current system
thread limit caps hard-limit changes.

### How a process is born

The first user processes are not forked. `Process::create_elf` allocates
a pid, builds an address space, loads an ELF (static, dynamic, or
`PT_INTERP`), maps the stack and the vDSO, and writes an empty argv.
`Process::start` then calls `proc_attach_thread`, which allocates the
main TCB, a 64 KiB kernel stack, a TLS block, and a trap frame whose
`ELR` is the ELF entry and whose `SPSR` is EL0t. `Process::run` is
`start` followed by a kernel-side `join` on that pid.

A process started this way has no parent until something forks. Fork is
what fills in `parent` and the sibling list.

### Exit

`exit_with` is process death. It sends `SIGCHLD` to the parent, drops
other threads, frees the address space and the file table, orphans
children, and becomes a `PROC_ZOMBIE` with `exit_status` set. The zombie
stays in the process table until the parent `waitpid` / `waitid`, a
pidfd wait, or `Process::join` reaps it. The reaper wakes whoever is
parked in `wait_thread`.

A non-main thread that exits while siblings remain does not do this.
`thread_exit` ends that thread only. If it was created with
`CLONE_CHILD_CLEARTID`, the kernel zeroes that user word and wakes one
futex waiter. The main thread exiting, or the last live thread exiting,
always becomes `exit_with`.

`THREAD_UF_JOINABLE` threads stay `DEAD` until `thread_join` or
`thread_detach`. Detached threads, including every `CLONE_THREAD`
thread, free their kernel stack and return the TCB immediately.

## Fork

`Process::fork` is `clone` with every flag and pointer zero. The
`clone` syscall with only `SIGCHLD` in the flags (the usual libc
`fork`) takes the same path. The child is a new process:

1. A new pid is allocated, subject to `RLIMIT_NPROC` and the pid
   ceiling.
2. Credentials, nice, rlimits, session, process group, controlling tty,
   signal handlers, and the signal mask are copied. The pending set is
   cleared. The child is linked under the caller as parent.
3. `AddrSpace::clone_from` builds a new page-table tree. Writable
   private pages become copy-on-write in both parent and child.
   `MAP_SHARED` pages stay shared and writable. Locked pages are copied
   immediately. See [memory.md](memory.md).
4. The file-descriptor table is copied (`FdTable::clone_from`), not
   shared. The cwd is part of that copy.
5. The dynamic-linker object list is cloned so a zygote's preloads are
   not mapped a second time.
6. A new main thread is attached. Its trap frame is a copy of the
   caller's, with `x0` set to 0, so the child resumes at the instruction
   after the `svc` and sees a zero return. Its user `SP` is the
   caller's, unless `child_stack` was non-zero. Its tid equals the new
   pid.
7. The child thread is made ready. The parent returns the child pid.

The child does not share the address space. `CLONE_VM`, `CLONE_FILES`,
`CLONE_FS`, and `CLONE_SIGHAND` are rejected on this path. A fork is
always a new process with its own page tables and its own file table.

Flags a process-creating clone may set, besides the low byte:

| Flag | Effect |
| --- | --- |
| low 8 bits | The signal sent to the parent when the child exits. `0` sends none. `fork` passes `SIGCHLD` |
| `CLONE_PIDFD` | A pidfd for the child is installed in the parent and written to the pidfd pointer. Cannot be combined with `CLONE_PARENT_SETTID` |
| `CLONE_PARENT_SETTID` | The child pid is written to the parent's user word before the child is made runnable |
| `CLONE_CHILD_SETTID` | The child pid is written to `child_tid` in the child's address space |
| `CLONE_CHILD_CLEARTID` | That word is zeroed, and one futex waiter is woken, when the child exits |
| `CLONE_SYSVSEM` | Accepted, no extra behavior |
| `CLONE_SETTLS` | The child's `TPIDR_EL0` is the `tls` argument. Otherwise it inherits the caller's |
| `child_stack != 0` | The child's user `SP` is that value. Zero keeps the parent's |

`clone3` passes the same structure. Its stack pointer is
`stack + stack_size` (the high end, because the user stack grows down).
The exit signal is a separate field and is folded into the low byte of
the flags.

If the parent is being ptraced, `Ptrace::maybe_fork_event` may stop the
parent and report the new pid before the syscall returns.

## Exec

`execve` replaces the calling process's image and keeps the pid. It does
not create a process and it does not return to the old program on
success.

1. Every other thread of this process is descheduled and destroyed
   (`UThread::kill_others`). The caller remains.
2. `argv` and `envp` are copied in from user memory. At most 1024 strings
   each, together at most 128 KiB (`k_exec_max_args`, `k_exec_arg_max`).
3. The file is read from the vnode (davefs into a kernel buffer, or a
   ramfs/tmpfs byte span).
4. A fresh address space is built: the ELF's `PT_LOAD` segments, the
   user stack, and the vDSO. A `PT_INTERP` image loads the interpreter
   and publishes the full auxv; a static image does too when its program
   headers fit in the auxv page. The stack image is described in
   [auxv.md](auxv.md).
5. The old address space is swapped out only after the new one exists.
   If loading the interpreter or the dynamic main fails, the old space
   is swapped back and `execve` returns an error. Once that load
   succeeds the old space is destroyed. A failure after that (writing
   the new stack, allocating TLS) still returns an error, but the old
   image is already gone.
6. `brk` returns to `USER_HEAP_BASE` and the mmap bump returns to
   `USER_MMAP_BASE`. The DSO bump is left where the loader put it, so
   `ld-daveos.so` is not mapped over.
7. Signal handlers, the pending set, the signal mask, and this thread's
   alternate signal stack are cleared.
8. A new TLS block is allocated and installed in `TPIDR_EL0`. The
   thread's user `SP` becomes the new stack top. `FD_CLOEXEC`
   descriptors are closed.
9. A set-uid or set-gid bit on the file sets the effective and saved ids
   to 0 (the file owner is treated as root). `ExecCapabilities` recomputes
   the capability sets.
10. The syscall trap frame is zeroed. `ELR` is the new entry (the
    interpreter, or the ELF entry for a static image) and `SPSR` is EL0t.

The same thread, pid, file table (minus close-on-exec), credentials
(unless a set-id bit fired), session, and process group continue. The
address space, the other threads, and the signal disposition do not.

## Clone of a thread

`clone` with `CLONE_THREAD` does not create a process. It adds a thread
to the caller. Linux requires the sharing flags that make a thread a
thread; DaveOS requires them too and rejects the call if any are
missing:

```
CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD
```

Those flags are not implemented as separate switches. The new thread
shares the process, so it already has the same address space, cwd, file
table, and signal handlers. `CLONE_PIDFD` is rejected. The low byte
(exit signal) must be clear.

Optional flags:

| Flag | Effect |
| --- | --- |
| `CLONE_SYSVSEM` | Accepted, no extra behavior |
| `CLONE_SETTLS` | `TPIDR_EL0` is set from the `tls` argument |
| `CLONE_PARENT_SETTID` | The new tid is written to `parent_tid` in this address space |
| `CLONE_CHILD_SETTID` | The new tid is written to `child_tid` |
| `CLONE_CHILD_CLEARTID` | `child_tid` is stored on the thread and zeroed, with one futex wake, when the thread exits |
| `child_stack != 0` | User `SP` for the new thread. Zero keeps the caller's `SP` |

The new trap frame is a copy of the caller's with `x0 = 0`, placed on a
fresh 64 KiB kernel stack. The parent returns the new tid, not the pid.
The new thread is detached (`THREAD_UF_DETACHED | THREAD_UF_CLONE`) and
is not joinable through `thread_join`. Its alternate signal stack starts
disabled. It runs at the process nice priority.

Exiting this thread does not kill the process. Exiting the main thread,
or exiting when it is the last one, does.

## The other way to make a thread

`THREAD_CREATE` (`Process::thread_create`) is the DaveCC guest-thread
syscall, separate from `clone`. It allocates a 256 KiB anonymous user
stack in the mmap window and a TLS block, then enters at
`USER_THREAD_TRAMP_BASE`. The trampoline calls an optional `tls_init`,
the user function, an optional `tls_fini`, and `THREAD_EXIT`. The thread
is joinable. `thread_join` parks the caller until the target exits and
then reaps it; `thread_detach` makes it self-reaping. This path is what
the in-tree runtime uses for workers. `clone(CLONE_THREAD)` is the
Linux-shaped path, used by a libc that builds its own stack and TLS.

Both end in the same place: a TCB on `Process::threads`, scheduled like
any other thread, sharing that process's address space and file table.
