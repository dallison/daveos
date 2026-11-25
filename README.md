# DaveOS

An aarch64 operating system built from scratch with [DaveCC](https://github.com/dallison)
(`~/c_compiler`). Early bring-up targets QEMU's `virt` machine; Raspberry Pi
hardware support is deferred until more of the OS exists.

## Toolchain

Built with DaveCC’s **DaveOS** target (guest syscall ABI over `svc #0`):

| Piece | Tool |
| --- | --- |
| Compiler / assembler | `davecc-daveos` (`-target aarch64-unknown-daveos-davecc`) |
| Linker | `daveld` |
| C / C++ libraries | `libcaarch64.a` (Dave guest numbers) |

Set `DAVECC_ROOT` if your DaveCC tree is not at `~/c_compiler`.

## Hello world (QEMU serial)

```bash
brew install qemu   # once
make                # BOARD=qemu-virt (default)
make run
```

You should see:

```text
Hello from DaveOS
svc write ok
heap ok via DaveCC malloc
free ok
pmm: … free / … pages
proc 1 (hello): entry 80000… …
entering EL0 (hello)
hello from EL0
back from EL0 (hello) status 0 …
proc 2 (bye): …
bye from EL0 / status 42 …
proc 3 (fault): …
about to fault / fault kill / status -11 …
proc … (fork): …
child from fork / parent reaped ok …
threads + svc: sleep/yield/write
starting RT scheduler
rt wake 1 (bg spun 0)
…
```

Exit QEMU with `Ctrl-a` then `x`.

## Processes

Processes live on a heap-allocated linked list. `proc_create_elf` loads
an AArch64 ELF64 (`PT_LOAD` via `elf_load_image`, using DaveCC libc
`<elf.h>` types), maps a user stack, and `proc_run` enters EL0.

`SYS_EXIT` / faults call `proc_exit_current`: user pages are freed and the
process becomes a **zombie** holding only its exit status. `proc_wait(pid)`
(or `proc_wait_any`) reaps the zombie and frees the `Process` object.
PMM is fully reclaimed at exit; the zombie is just a kernel heap node.

User programs are linked separately (`user/link.ld` at `0x80000000`) and
embedded in the kernel with `.incbin`.

| VA | Contents |
| --- | --- |
| `e_entry` / `PT_LOAD` | ELF segments (RX / RW / R) |
| `0x80010000` | User stack (RW, 2 pages, kernel-provided) |

Boot runs `hello`, `bye`, `fault`, then `fork` ELFs back-to-back, waits
each zombie, and checks PMM free counts after exit.

## Fork

`DAVEOS_SYS_FORK` (200) clones the current user address space (`vmm_clone`)
and, until processes are schedulable, runs the child to completion nested
inside the parent's fork syscall (child sees `x0=0` at the instruction
after `svc`). The parent then resumes with the child pid. Children are
linked via `Process.parent`; `DAVEOS_SYS_WAITPID` (201) reaps only the
caller's children. `DAVE_SYS_GETPID` is also wired.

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

DaveCC guest ABI: number in `x16`, args in `x0`–`x5`, `svc #0`. Handled:
`WRITE`, `YIELD`, `SLEEP`, `HEAP_LOCK`/`UNLOCK`, `THREAD_SELF`, `GET_TP`,
`MONOTONIC_TIME`, `EXIT`/`ABORT` (EL0 exit returns from `enter_el0`).

EL0 pointer args go through `copyin` / `copyout`, which only accept mapped
user pages at VA ≥ `0x80000000` (TTBR0 user L1 has no kernel/MMIO clone).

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
| (future Pi) | Not started |

## Layout

```text
kernel/           boot, vectors, EL0, PMM/VMM, ELF load, process, uaccess, …
user/             EL0 ELF sources + link.ld (hello, bye, fault)
plat/qemu-virt/   board.h, link.ld (high VA), mmu map
tools/            elf_phys_load.py (high ELF → QEMU phys load)
```
