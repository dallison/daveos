# Linux-style task ids

Every user thread gets an id from the same space as process ids. `getpid`
stays the thread-group id. `gettid` is a globally unique task id. The main
thread's tid equals its pid. A non-leader tid can be passed to `kill`,
`tgkill`, `sched_*`, `F_SETOWN`, and `pidfd_open(..., PIDFD_THREAD)`.

`pidfd_getfd` is already on main. A thread-scoped pidfd still uses the
process fd table, so `pidfd_getfd` copies from `Process::fds` either way.

## What is wrong today

`proc_alloc_id` hands out pid N as slot N−1 of `proc_table`. `UThread::link`
sets the main thread's tid to that pid, then gives every other thread the
next value of `Process::next_tid`, skipping 0 and the pid. Those numbers are
process-local. `pidfd_open` and `kill` call `proc_find`, so a non-leader tid
is either missing or is some other process. `find_sched_thread` scans every
process and returns the first thread whose local tid matches, so the same
small tid in two processes is ambiguous. `clone(CLONE_THREAD)` rejects
`CLONE_PIDFD`.

`pthread_t` in DaveCC libc is this tid (`SYS_THREAD_CREATE` /
`SYS_gettid`), and `pthread_kill` is `tgkill(getpid(), tid, sig)`. Once the
kernel returns a global tid, libc keeps working.

Kernel threads stay out of this space. They are published at
`k_kthread_pid_base + sched slot` (10000) and use `Thread::id`, the
scheduler slot. User task ids must stay below 10000. `set_pid_max` can
currently raise the ceiling to `DAVEOS_PID_CAP` (65536), which overlaps
that range. Cap the user id ceiling at `k_kthread_pid_base - 1`.

## Id table

Keep `proc_table` as the owner of `Process` objects, indexed by thread-group
id. Add a parallel non-owning table, one slot per id, allocated with the
process table:

```cpp
// Slot i is task id i+1. Null means the id is free.
// A reserved sentinel means alloc returned the id and the caller has not
// published a Thread yet.
Thread** task_by_id;
```

`proc_alloc_id` runs under the same `IrqSave` it uses now. It returns the
lowest id whose process slot is empty and whose `task_by_id` slot is null,
then stores the sentinel before returning. `proc_table_insert` still
publishes the `Process`. Publishing the leader `Thread` replaces the
sentinel. A failed `create_elf` / `clone` clears the sentinel when it drops
the id.

`proc_find(id)` still returns a `Process` only when this id is a thread-group
id. A non-leader tid looks up as null.

`task_find(id)` returns the `Thread` in that slot, or null for a free or
still-reserved id. The leader's slot points at the main thread, so
`task_find(pid)` and `task_find(tid)` are the same function.

Drop `Process::next_tid`. `UThread::link` for a non-leader calls
`proc_alloc_id`, stores the `Thread*`, and sets `Thread::tid`. The main
thread still uses `p->id` and occupies that slot. `unlink` / `finish_exit`
clears a non-leader slot only after the thread is marked
`THREAD_UF_EXITED` and removed from `Process::threads`, so a `tgkill` in
between returns `ESRCH` rather than hitting a recycled tid. The leader id
stays reserved until `proc_table_remove` (zombie reap), matching the pid
lifetime today.

`RLIMIT_NPROC` already counts live user threads. Each thread now also
consumes one id, so a process that is near `pid_max` can fail
`clone(CLONE_THREAD)` or `THREAD_CREATE` with the same `EAGAIN` a `fork`
gets when the id space is full. That is the Linux `pid_max` behavior.

## Syscalls

`getpid` returns `Process::id` for every thread in the group. `gettid`
returns `Thread::tid`. `clone` of a process returns the new pid. `clone` of
a thread and `THREAD_CREATE` return the new global tid. `CLONE_PARENT_SETTID`
and `CLONE_CHILD_SETTID` already write `Thread::tid`.

`kill(pid > 0)`:

1. `proc_find(pid)` hits a thread group: signal that process, as now.
2. Otherwise `task_find(pid)` hits a live non-leader: signal `thread->proc`,
   the whole group. Linux `kill` of a non-leader tid does this.
3. Otherwise `ESRCH`.

`SIGKILL`, `SIGSTOP`, and `SIGCONT` stay group-wide. An exited tid is
`ESRCH` even while its process is still alive.

`tgkill(tgid, tid, sig)` looks up `task_find(tid)` and requires
`thread->proc->id == tgid` and the thread not exited. A tid from another
process, or a tid reused by another group, is `ESRCH`. Directed signals
still set `Thread::sig_pending`. `SIGKILL` / `SIGSTOP` / `SIGCONT` still
go through `kill(tgid)`.

`find_sched_thread` becomes `task_find`. `tid == 0` stays "current thread".
`sched_setscheduler`, `sched_getscheduler`, `sched_getparam`, and the
affinity calls then name one task in the system.

`F_SETOWN` of a positive id succeeds when `proc_find` or `task_find` hits a
live task. Delivery already goes through `Process::kill`, so an owner that
is a non-leader tid signals that thread's group. There is no `F_SETOWN_EX`
/ `F_OWNER_TID` in this change.

`waitpid` / `waitid` keep waiting on thread-group leaders. A non-leader tid
is not a child and returns `ECHILD`.

## pidfd

`PIDFD_THREAD` is `0x80`, aarch64 `O_EXCL`, the Linux 6.9 flag.
`PIDFD_NONBLOCK` stays `0x800`. Any other flag is `EINVAL`.

`pidfd_open(id, 0)` requires a thread-group leader (`proc_find`). A
non-leader tid is `EINVAL`. The fd polls and wakes on process exit, as
`PidFd` does now.

`pidfd_open(id, PIDFD_THREAD)` accepts any live or zombie task id.
`task_find` supplies the `Thread`. The `PidFd` records that thread. Poll
wakes when that thread exits (`finish_exit`, and process teardown, which
exits every thread). For the leader, thread exit is already process exit
on DaveOS (the main thread's `thread_exit` calls `exit_with`), so a
leader opened with `PIDFD_THREAD` behaves like a process pidfd.

`pidfd_send_signal` on a process pidfd keeps calling `kill` on the group.
On a thread pidfd it calls `tkill` for that tid. `SIGKILL`, `SIGSTOP`, and
`SIGCONT` still hit the group, which `tkill` already does.

`pidfd_getfd` copies from the process fd table in both cases. Threads share
that table (`CLONE_FILES`).

`waitid(P_PIDFD)` reaps only a process pidfd whose target is a child of the
caller. A non-leader thread pidfd is `EINVAL`.

`clone` with `CLONE_PIDFD | CLONE_THREAD` is legal when the rest of the
thread-flag check passes. The installed pidfd is thread-scoped, same as
`pidfd_open(tid, PIDFD_THREAD)`. `CLONE_PIDFD` on a new process stays
process-scoped.

## procfs

`readdir` of `/proc` keeps listing thread-group leaders and the synthetic
kernel-thread pids. It uses `Process::find`, so non-leader ids stay out of
the directory listing.

Lookup of `/proc/<id>` also succeeds for a live non-leader tid. The node
is a `PidDir` keyed by that tid. `format_status` resolves the id: when it
is a non-leader, `Pid` is the tid and `Tgid` is `thread->proc->id`; when it
is a leader, both stay the process id, as they are today. `Threads` stays
the group's `live_threads`. Other per-pid files (`maps`, `fd`, `cmdline`,
`exe`) describe the shared process.

`/proc/<tgid>/task/<tid>` already looks up `Thread::tid`. Names become
global ids with no extra scheme. `format_task_status` already prints
`Tgid` as the process id and `Pid` as `Thread::tid`. Update the comment
that calls that pid process-local.

`nproc_now` in `user/aarch64/thread_demo.c` opens `/proc/1` … `/proc/4096`
and adds each file's `Threads` count. Once a non-leader tid has a status
file, that loop would add the group once per task. Count a status file
only when its `Pid` equals its `Tgid`.

## Docs and tests

Update the tid paragraphs in `docs/scheduler.md` (the "Tids follow Linux
for the initial thread and then go local" section, and the clone section
that says `CLONE_PIDFD` is rejected on a thread). Update the `procfs.h`
comment that kernel-thread pids sit above `PROC_CAP`.

Add checks to `user/aarch64/thread_demo.c`:

- A second thread's `gettid()` differs from `getpid()`, and from every
  live pid.
- `kill(tid, SIGUSR1)` is delivered to that process.
- `tgkill(getpid(), tid, SIGUSR1)` is delivered to that thread.
- `tgkill` of that tid with another process's pid returns `ESRCH`.
- `pidfd_open(tid, 0)` returns `EINVAL`.
- `pidfd_open(tid, PIDFD_THREAD)` returns an fd that polls readable when
  that thread exits and the process is still alive.
- `pidfd_open` of the leader still polls on process exit.
- `/proc/self/task/<tid>/status` names that tid, and `/proc/<tid>/status`
  reports `Pid` as the tid and `Tgid` as the process.
- After the thread exits, `tgkill(getpid(), tid, 0)` returns `ESRCH`.

`clone_demo` should accept `CLONE_PIDFD` on a `CLONE_THREAD` child and
see the pidfd become readable on that thread's exit.

## Order of work

1. Cap `set_pid_max` below `k_kthread_pid_base`. Reserve ids in
   `task_by_id` from `proc_alloc_id`.
2. Allocate non-leader tids there in `UThread::link`, and release them in
   `finish_exit`. Delete `next_tid`.
3. Add `task_find`. Point `kill`, `tkill`, and `find_sched_thread` at it.
4. Accept a live tid in `F_SETOWN`.
5. Add `PIDFD_THREAD`, thread-scoped `PidFd` wakeups, and
   `CLONE_PIDFD | CLONE_THREAD`.
6. Resolve `/proc/<tid>` to the thread, and teach `nproc_now` to count
   leaders only.
7. Update `docs/scheduler.md` and the tests above. Run `thread_demo` and
   `clone_demo` under QEMU, waiting at most 10 seconds for each boot.
