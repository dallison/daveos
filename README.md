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
timer IRQs armed
tick 1
…
timer OK
```

Exit QEMU with `Ctrl-a` then `x`.

Boot installs EL1 exception vectors, identity-maps MMIO as Device-nGnRnE and
RAM as Normal WB, enables the MMU, then prints with DaveCC's `printf`.
`write(2)` is hooked to the PL011 UART (board base from `plat/qemu-virt`).
Sync faults dump ESR/FAR/ELR over the serial console. `malloc` / `free` wrap
DaveCC's underlying allocator (1 MiB `__davecc_guest_heap_storage`) with IRQ
masking; a stub for `__davecc_heap_thread_cleanup` keeps libc's TLS guest_heap
out of the link. The generic physical timer then fires through GICv2 and
prints `tick N` once per second.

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
kernel/           arch-common boot, vectors, drivers, heap, libc hooks, main
plat/qemu-virt/   board.h, link.ld, mmu map for QEMU virt
```
