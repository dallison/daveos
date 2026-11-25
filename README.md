# DaveOS

An aarch64 operating system built from scratch with [DaveCC](https://github.com/dallison)
(`~/c_compiler`). Early bring-up targets QEMU's `virt` machine; Raspberry Pi
hardware support is deferred until more of the OS exists.

## Toolchain

Everything is built with DaveCC — no host clang/gcc, no system linker, no
hosted libc:

| Piece | Tool |
| --- | --- |
| Compiler / assembler | `davecc-aarch64` |
| Linker | `daveld` (DaveCC's ELF linker) |
| C / C++ libraries | `libcaarch64.a` from DaveCC |

Set `DAVECC_ROOT` if your DaveCC tree is not at `~/c_compiler`.

## Hello world (QEMU serial)

```bash
brew install qemu   # once
make                # BOARD=qemu-virt (default)
make run            # qemu-system-aarch64 -M virt … -serial stdio
```

You should see:

```text
Hello from DaveOS
heap ok via DaveCC malloc
free ok
threads: rt prio 1, bg prio 20, tick 100 Hz
starting RT scheduler
rt wake 1 (bg spun 0)
rt wake 2 (bg spun …)
…
```

Exit QEMU with `Ctrl-a` then `x`.

Boot installs EL1 exception vectors, identity-maps MMIO as Device-nGnRnE and
RAM as Normal WB, enables the MMU, then prints with DaveCC's `printf`.
`write(2)` is hooked to the PL011 UART (board base from `plat/qemu-virt`).
Sync faults dump ESR/FAR/ELR over the serial console. `malloc` / `free` wrap
DaveCC's underlying allocator with IRQ masking.

## Real-time threads

Fixed-priority preemptive scheduling (priority 0 = highest, 31 = idle). A
runnable higher-priority thread always preempts a lower one; equal priorities
are FIFO with no time slicing. The generic timer ticks at 100 Hz. Threads can
`thread_yield` or `thread_delay(ticks)`. Context switches save full GP + FP
state so `printf` is safe across preemption.

The demo runs a prio-1 periodic task (`thread_delay(10)` ≈ 100 ms) over a
prio-20 CPU spinner; `bg spun` climbs only while RT is sleeping.

## Boards

| `BOARD=` | Status |
| --- | --- |
| `qemu-virt` | Default — QEMU `-M virt` |
| (future Pi) | Not started; add `plat/<name>/` when ready |

```bash
make BOARD=qemu-virt
```

Each board directory supplies `board.h` (MMIO bases, IRQ IDs, RAM layout),
`link.ld`, and `mmu.c` (early identity map). Shared drivers (PL011, GICv2,
generic timer) live under `kernel/` and read constants from `board.h`.

## Layout

```text
kernel/           boot, vectors, drivers, RT sched, heap, libc hooks, main
plat/qemu-virt/   board.h, link.ld, mmu map for QEMU virt
```
