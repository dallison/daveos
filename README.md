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
proc 1 (hello): …
entering EL0 (hello)
hello from EL0
back from EL0 (hello) status 0 …
proc 2 (bye): …
entering EL0 (bye)
bye from EL0
back from EL0 (bye) status 42 …
proc 3 (fault): …
entering EL0 (fault)
about to fault
fault: … FAR=0000000080100000 … (kill proc 3)
back from EL0 (fault) status -11 …
threads + svc: sleep/yield/write
starting RT scheduler
rt wake 1 (bg spun 0)
…
```

Exit QEMU with `Ctrl-a` then `x`.

## Processes

Processes live on a heap-allocated linked list. `proc_create` builds a
user address space (cloned kernel identity L1 + mapped text/stack),
`proc_run` activates it and enters EL0, and `SYS_EXIT` calls
`proc_exit_current` which frees the process's PMM pages; `proc_destroy`
then unlinks and frees the process node.

| VA | Contents |
| --- | --- |
| `0x80000000` | User text (RX, copied from `user/*.S`) |
| `0x80010000` | User stack (RW, 2 pages) |

Boot runs `hello`, `bye`, then `fault` back-to-back and checks that PMM
free counts match after each destroy.

## Page faults

Data or instruction aborts from EL0 kill the current process
(`PROC_EXIT_FAULT` = -11) and return from `proc_run`. Kernel (EL1)
aborts still halt.

## EL0 userspace

`enter_el0()` sets `SP_EL0` / `ELR_EL1` / `SPSR_EL1=EL0t` and `eret`s.
Lower-EL sync/IRQ vectors share the kernel trap-frame path. Each demo
process runs at `USER_CODE_BASE`, calls `SYS_WRITE` / `SYS_EXIT` via
`svc` (or faults), and returns to the kernel with its pages freed.

## Syscalls

DaveCC guest ABI: number in `x16`, args in `x0`–`x5`, `svc #0`. Handled:
`WRITE`, `YIELD`, `SLEEP`, `HEAP_LOCK`/`UNLOCK`, `THREAD_SELF`, `GET_TP`,
`MONOTONIC_TIME`, `EXIT`/`ABORT` (EL0 exit returns from `enter_el0`).

EL0 pointer args go through `copyin` / `copyout`, which only accept mapped
user pages at VA ≥ `0x80000000` (not the cloned identity kernel/MMIO
blocks).

## Real-time threads

Fixed-priority preemptive scheduling (0 = highest), 100 Hz tick.

## Boards

| `BOARD=` | Status |
| --- | --- |
| `qemu-virt` | Default — QEMU `-M virt` |
| (future Pi) | Not started |

## Layout

```text
kernel/           boot, vectors, EL0, PMM/VMM, process, uaccess, RT sched, svc, drivers, main
user/             EL0 programs (hello.S, bye.S, fault.S)
plat/qemu-virt/   board.h, link.ld, mmu map
```
