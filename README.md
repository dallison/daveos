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
entering EL0
hello from EL0
back from EL0
threads + svc: sleep/yield/write
starting RT scheduler
rt wake 1 (bg spun 0)
…
```

Exit QEMU with `Ctrl-a` then `x`.

## EL0 userspace

`enter_el0()` sets `SP_EL0` / `ELR_EL1` / `SPSR_EL1=EL0t` and `eret`s.
Lower-EL sync/IRQ vectors share the kernel trap-frame path. The demo
program in `user/hello.S` runs at EL0, calls `SYS_WRITE` / `SYS_EXIT` via
`svc`, and returns to the kernel.

RAM is identity-mapped executable at EL0 for this bring-up (shared with the
kernel image). Per-process page tables come later.

## Syscalls

DaveCC guest ABI: number in `x16`, args in `x0`–`x5`, `svc #0`. Handled:
`WRITE`, `YIELD`, `SLEEP`, `HEAP_LOCK`/`UNLOCK`, `THREAD_SELF`, `GET_TP`,
`MONOTONIC_TIME`, `EXIT`/`ABORT` (EL0 exit returns from `enter_el0`).

## Real-time threads

Fixed-priority preemptive scheduling (0 = highest), 100 Hz tick.

## Boards

| `BOARD=` | Status |
| --- | --- |
| `qemu-virt` | Default — QEMU `-M virt` |
| (future Pi) | Not started |

## Layout

```text
kernel/           boot, vectors, EL0 enter, RT sched, svc, drivers, main
user/             EL0 programs (hello.S)
plat/qemu-virt/   board.h, link.ld, mmu map
```
