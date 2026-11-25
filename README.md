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
threads + svc: sleep/yield/write
starting RT scheduler
rt wake 1 (bg spun 0)
rt wake 2 (bg spun …)
…
```

Exit QEMU with `Ctrl-a` then `x`.

## Syscalls

DaveCC guest ABI (`davecc_guest_syscalls.h`): number in `x16`, args in `x0`–`x5`,
`svc #0`. Handled numbers so far:

| Number | Name | Behavior |
| --- | --- | --- |
| 4 | `WRITE` | UART out |
| 11/12/22/19 | `ABORT` / `EXIT*` / `THREAD_EXIT` | retire thread |
| 20/21 | `HEAP_LOCK` / `UNLOCK` | mask IRQs in SPSR |
| 23 | `THREAD_YIELD` | priority yield |
| 28 | `THREAD_SLEEP` | sleep `timespec` (100 Hz ticks) |
| 17 | `THREAD_SELF` | thread id |
| 18 | `GET_TP` | `TPIDR_EL0` |
| 24 | `MONOTONIC_TIME` | µs from sched ticks |

`printf` still uses the linked `write(2)` UART hook; the demo also calls
`syscall(SYS_WRITE, …)` to exercise `svc`.

## Real-time threads

Fixed-priority preemptive scheduling (0 = highest). Higher priority always
wins; equal priority is FIFO (no time slice). Timer at 100 Hz.

## Boards

| `BOARD=` | Status |
| --- | --- |
| `qemu-virt` | Default — QEMU `-M virt` |
| (future Pi) | Not started |

## Layout

```text
kernel/           boot, vectors, drivers, RT sched, svc, heap, main
plat/qemu-virt/   board.h, link.ld, mmu map
```
