# DaveOS

An operating system built from scratch with [DaveCC](https://github.com/dallison)
(`~/c_compiler`). The first port is **aarch64** on QEMU's `virt` machine;
architecture- and board-specific code is split so more targets can be added
without tangling the portable kernel.

The kernel is written in **C++26** (`-fno-exceptions`, no RTTI), aimed at a
fully safe RTOS style: `KRefPtr` / `std::unique_ptr` for ownership,
`std::expected` (`KResult`) for fallible APIs, concepts (`PathLike`,
`IntrusiveRefCounted`, `KernelObject`), `std::span` / `string_view`, and
`std::inplace_vector` for fixed-capacity tables. Subsystems are real
classes — `Pmm`, `Uart`, `Gic`, `Timer`, `AddrSpace`, `Thread`/`Scheduler`,
`Process`, `ElfLoader`, plus the `UAccess` and `Vmm` namespaces. Assembly
(`*.S`) and the C libc still call thin `extern "C"` entry points (`mmu_*`,
`exception_*`, `irq_handle`, `sched_*`, `enter_el0`, `cpu_*`, `timer_*`, the
`malloc`/`write` wrappers).

## Layout

| Path | Role |
| --- | --- |
| `kernel/` | Portable kernel C++ |
| `arch/<cpu>/` | CPU bring-up, traps, GIC/timer asm (e.g. `arch/aarch64/`) |
| `plat/<board>/` | Board headers, early MMU, linker script |
| `user/<cpu>/` | EL0 demo programs + user linker script |
| `tools/` | Host helpers (`elf_phys_load.py`) |
| `docs/` | Memory, scheduler, safety, and ABI notes ([memory](docs/memory.md), [scheduler](docs/scheduler.md), [safety](docs/safety.md), [auxv](docs/auxv.md)) |

## Toolchain

**DaveCC only** — no clang/gcc in the DaveOS build. Bazel pulls DaveCC via
`local_path_override` → `../c_compiler` (i.e. `~/c_compiler` when this repo
is `~/daveos`). Target builds use a real `rules_cc` toolchain
(`//platforms:daveos_aarch64` + `//cc:daveos_cc_toolchain`) so each TU is a
separate `CppCompile` action.

| Piece | Tool |
| --- | --- |
| Compiler / assembler / linker | `@davecc//:davecc` (`-target aarch64-unknown-daveos-davecc -std=c++26`) |
| C / C++ libraries | `@davecc//:libc_daveos` via `//cc:libc_daveos` |

## Hello world (QEMU serial)

```bash
brew install qemu   # once

# Bazel (preferred) — kernel + ext4 rootfs.img on virtio-blk
bazel build //:kernel //:rootfs_img
# Interactive shell — merges into /tmp/daveos_rootfs.img
# (keeps /home and etc/{passwd,group,shadow,sudoers,shells})
bazel build //:qemu_cmd && bazel-bin/qemu_cmd.sh
# SSH over QEMU user-net (hostfwd :2222 → guest :22; empty password, -B):
#   ssh -p 2222 root@localhost uname -a
# Telnet shell over QEMU user-net (hostfwd :2323 → guest :23):
#   nc localhost 2323
# Automated smoke suite (ephemeral pristine image; daveos.mode=smoke)
bazel build //:qemu_smoke && bazel-bin/qemu_smoke.sh
# Multi-stage: QEMU -bios U-Boot → bootelf → DaveOS (firmware/ blob)
bazel build //:qemu_uboot_cmd && bazel-bin/qemu_uboot_cmd.sh
bazel build //:qemu_uboot_smoke && bazel-bin/qemu_uboot_smoke.sh

# Raspberry Pi 4 SD image (see docs/rpi4.md)
bazel build //:rpi4_sd_img         # → bazel-bin/daveos-rpi4.img
bazel build //:rpi4_uboot_sd_img   # → bazel-bin/daveos-rpi4-uboot-only.img
# Reset the persistent rootfs (wipe /home + local accounts) if needed:
#   rm -f /tmp/daveos_rootfs.img

# force-legacy=false selects modern virtio-mmio (DaveOS probes version 2).
# Cmdline is a tiny FDT at 0x4c000000 (QEMU ELF -kernel leaves x0==0, so
# -append alone does not deliver bootargs; launchers use -device loader).
# Launchers stamp daveos.epoch=<host unix seconds> so date / ls -l match
# the host clock. U-Boot launchers stage kernel.elf at 0x43000000 (force-raw).

# Or the Makefile wrapper (still DaveCC-only via PATH)
make                # ARCH=aarch64 BOARD=qemu-virt
make run            # interactive sh (daveos.mode=shell)
make smoke          # automated EL0 / sh suite
```


You should see:

```text
Hello from DaveOS
svc write ok
heap ok via DaveCC malloc
free ok
pmm: … free / … pages
proc 1 (hello): entry 80000… …
starting scheduler
starting EL0 (hello) / joined …
bye / fault / fork (child from fork, parent reaped ok) …
all tests done; halting
…
```

Exit QEMU with `Ctrl-a` then `x`.

## Processes

Processes are indexed by pid in a `std::unordered_map` (average O(1)
lookup) with per-parent child lists for wait/orphan. Physical frames use
an intrusive free-page stack; sleepers sit in a `wake_tick` multimap;
ready priority uses a bitmask + `ctz`; TCBs use an unused freelist.
`Process::create_elf` loads an AArch64 ELF64 (`PT_LOAD` via `ElfLoader`,
using DaveCC libc `<elf.h>` types), maps a user stack, and `Process::run`
enters EL0.

`SYS_EXIT` / faults call `proc_exit_current`: user pages are freed and the
process becomes a **zombie**. A blocked `waitpid` or `proc_join` reaps it.
PMM is fully reclaimed at exit; the zombie is just a kernel heap node.

User programs are linked separately (`user/aarch64/link.ld`) and installed
on the root filesystem. The kernel loads them by path (`/sbin/init`,
`/bin/hello`, `/bin/demo/thread_demo`). The vDSO is the only user ELF
linked into the kernel image.

| VA | Contents |
| --- | --- |
| `e_entry` / `PT_LOAD` | ELF segments (RX / RW / R) |
| `0x88000000` | Signal trampoline / vDSO helpers (RX) |
| `(1<<48)−8MiB`…`1<<48` | User stack (RW, grows down on fault, 8 MiB max) |

Boot runs `hello`, `bye`, `fault`, then `fork` ELFs back-to-back, waits
each zombie, and checks PMM free counts after exit.

## Schedulable user processes

Each live process owns a kernel `Thread` (dedicated kstack). Context
switches update `TTBR0` / `SP_EL0` / `proc_current`. `proc_start` makes a
process runnable; `proc_join` blocks a kernel thread until that pid
zombies and is reaped. Boot's `init` thread runs the ELF demos under the
scheduler, then starts the RT workload.

## Fork

`DAVEOS_SYS_FORK` (200) clones the user address space (`AddrSpace::clone_from`)
and enqueues a child thread that resumes after `svc` with `x0=0`. The parent
continues with the child pid; `DAVEOS_SYS_WAITPID` (201) blocks until a
matching child zombies (or reaps immediately). `DAVE_SYS_GETPID` is wired.

## brk / mmap

User VA layout (after ELF + stack):

| VA | Use |
| --- | --- |
| `0x88010000`… | `brk` / `sbrk` heap (grows up until the next mapping) |
| `0x90000000`… | preferred DSO / `ld-daveos.so` bump |
| `0xa0000000`… | preferred anonymous `mmap` / worker stacks |
| `(1<<48)−8MiB`…`1<<48` | main stack (grows down) |

User VA is a single 48-bit half (`T0SZ=16`); there are no separate brk/mmap
size windows.

`DAVEOS_SYS_BRK` (202) queries/sets the break; libc `sbrk` wraps it and
DaveOS userland `malloc` grows via `sbrk` (no fixed BSS arena). Kernel
malloc still uses a fixed 16 MiB BSS. `DAVE_SYS_MMAP` / `MUNMAP` support
anonymous private mappings (`MAP_ANONYMOUS`) plus file-backed /
`MAP_SHARED` tmpfs. Demo: `user/mem.S`.

## exec

`DAVEOS_SYS_EXEC` (203) replaces the current process image with an ELF read
from a filesystem path (for example `/bin/bye`). Failure leaves the old
address space intact; success rewrites the trap frame to the new `e_entry`.
Demo: `user/aarch64/exec.S` (`fork` + child `exec "/bin/bye"`, parent
waitpids for status 42).

## VFS / file descriptors

**davefs** is the root filesystem (`/`). Prefer a virtio-blk `rootfs.img`
(from `bazel build //:rootfs_img` / `tools/mkdavefs.py`); without a disk the
kernel formats a 1 MiB RamDisk as `/`. Boot layout:

| Path | Role |
| --- | --- |
| `/bin/*`, `/sbin/*`, `/lib/*` | Userspace from the root filesystem image. The kernel does not embed these files. |
| `/dev/console` | UART (`S_IFCHR`) |
| `/dev/ramdisk` | 1 MiB RamDisk node (`S_IFBLK`) when virtio holds `/` |
| `/ramdisk` | Empty mount point; `mount /dev/ramdisk /ramdisk` attaches davefs |
| `/tmp`, `/lib` | Present; AF_UNIX pathname sockets bind under `/tmp` |
| `/dev/shm` | tmpfs for POSIX `shm_open` / `MAP_SHARED` |

`/sbin/mount` / `/sbin/umount`: `mount` lists the table; `mount [-t type]
source target` (omit/`auto`/`ext4`/`davefs` probes the device; empty
ramdisk is formatted on first mount), `-t tmpfs|ramfs` for an in-memory
vnode ramfs, `mount --bind|-B source target`, and `umount target`.

`PATH` defaults to `/bin`. Rebuild/install: edit user programs, rebuild
`rootfs.img`, reboot with the virtio drive. Demo: `user/fs.S` /
`user/libc_demo.c` / `user/shell.c`.

## Pipes

`DAVE_SYS_PIPE` (84) creates a pipe and writes `{read_fd, write_fd}` to a
user `int[2]`. The ring buffer defaults to `PIPE_CAP_DEFAULT` (512) bytes
(configurable up to `PIPE_CAP_MAX` via `Pipe::create(capacity)`). Empty reads block
while writers remain (EOF when the last writer closes); full writes block
while readers remain (`-1` when the last reader closes). Waiting threads
are woken by the peer completing the I/O into their trap frame (same
pattern as `waitpid`). Demo: `user/pipe.S` (fork; parent writes, child
reads/prints).

## Signals

`DAVEOS_SYS_KILL` (204) queues a signal (`signal.h`, Linux-like numbers).
Default dispositions: `SIGCHLD` ignored; `SIGINT` / `SIGKILL` / `SIGTERM` /
`SIGUSR1` terminate the process with that signal; `waitpid` reports the
Linux wait(2) layout (`WIFSIGNALED`, `WTERMSIG`). Killing another process
with a fatal default unschedules it immediately; caught signals stay pending
until the target reaches a syscall delivery point.

`rt_sigaction` (`__NR_rt_sigaction` 134) installs a user handler (`DaveSigaction`
with `sa_handler` only; `SIG_DFL`/`SIG_IGN` as 0/1). Delivery pushes a `SigFrame`
on the user stack, sets `x0=sig`, `x30=vDSO __kernel_rt_sigreturn` (RX stub with
`movz x8,#139; svc #0`), and `ELR=handler`. `rt_sigreturn` (139) restores the
frame. `SIGKILL` cannot be caught. Demos: `user/signal.S` (default terminate),
`user/sighandler.S` (caught `SIGUSR1`).

## Page faults

Data or instruction aborts from EL0 kill the current process
(`PROC_EXIT_FAULT` = -11) and return from `proc_run`. Kernel (EL1)
aborts still halt.

## EL0 userspace

`enter_el0()` sets `SP_EL0` / `ELR_EL1` / `SPSR_EL1=EL0t` and `eret`s.
Lower-EL sync/IRQ vectors share the kernel trap-frame path. Each demo
ELF runs at its `e_entry`, calls `SYS_WRITE` / `SYS_EXIT` via `svc`
(or faults), and returns to the kernel with its pages freed.

## Syscalls

DaveOS native ABI (Linux aarch64 convention): number in `x8`, args in `x0`–`x5`,
`svc #0`. Linux-shaped calls use aarch64 `__NR_*` (e.g. `write` 64, `openat` 56,
`clone` 220, `wait4` 260). DaveOS-only / guest-shaped calls use
`DAVEOS_SYS_BASE` (`0x1000+`) for subspace, threads, sendfd, getprocs, etc.
(DaveCC’s host aarch64 interpreter keeps its own x16 + `DAVE_SYS_*` ABI.)

EL0 pointer args go through `copyin` / `copyout`, which only accept mapped
user pages at VA ≥ `0x10000` (`USER_VA_MIN`). The user TTBR0 L1 has no
kernel/MMIO clone, so low addresses are free for ELF images. Linux-style
static non-PIE ELF (`ET_EXEC` at `0x400000`) loads directly. DaveOS programs
link at `USER_CODE_BASE` (`0x80000000`). Every `PT_LOAD` must end at or below
`USER_ELF_END` (`0x88000000`, the sigtramp page).

## Higher-half kernel

The kernel is linked at `KERNEL_VA_BASE + PA`
(`0xffffff8000000000 + 0x40000000`). Boot enables TTBR0+TTBR1 with a shared
1 GiB L1 (identity for early bring-up, high half for the kernel), jumps to
high VAs, then switches TTBR0 to an empty user L1. QEMU still needs a
physical load address, so `make` builds `kernel.high.elf` and
`tools/elf_phys_load.py` rewrites `p_paddr` / `e_entry` into
`build/kernel.elf`.

## Real-time threads

Fixed-priority preemptive scheduling (0 = highest), 100 Hz tick.

## Boards

| `BOARD=` | Status |
| --- | --- |
| `qemu-virt` | Default — QEMU `-M virt` |
| `rpi4` | Raspberry Pi 4 Model B — see `docs/rpi4.md` |

## Layout

```text
kernel/           portable kernel, split by function
  abi/            types shared with userspace (kresult, syscall ABI)
  boot/           main, command line, ELF load, vdso
  mm/             physical and virtual memory
  sched/          scheduler, threads, locks
  time/           tick, timers, timezone
  proc/           processes, signals, syscalls, ptrace
  fs/             VFS, filesystems, file descriptors
  net/            IPv4, IPv6, TCP, UDP, unix sockets
  dev/            devices, block, virtio, usb, tty
  irq/            interrupts
  mod/            loadable modules
  kern/           log, random, uts, profiling
  subspace/       subspace server
  modules/        loadable module sources
user/             EL0 ELF sources + link.ld (hello, bye, fault)
plat/qemu-virt/   board.h, link.ld (high VA), mmu map
tools/            elf_phys_load.py (high ELF → QEMU phys load)
```

## License

DaveOS is licensed under the [Apache License, Version 2.0](LICENSE).
Third-party components keep their own licenses; firmware notes are in
[`firmware/README.md`](firmware/README.md).
