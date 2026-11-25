# DaveOS

An aarch64 operating system built from scratch with [DaveCC](https://github.com/dallison)
(`~/c_compiler`). Early bring-up targets QEMU's `virt` machine; Raspberry Pi
hardware support comes next.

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
make                # builds build/kernel.elf
make run            # qemu-system-aarch64 -M virt … -serial mon:stdio
```

You should see:

```text
Hello from DaveOS
```

Exit QEMU with `Ctrl-a` then `x`.

Boot installs EL1 exception vectors, identity-maps MMIO as Device-nGnRnE and
RAM as Normal WB, enables the MMU, then prints with DaveCC's `printf`.
`write(2)` is hooked to the PL011 UART at `0x09000000` (QEMU `virt`). Sync
faults dump ESR/FAR/ELR over the serial console. The generic physical timer
fires through the virt GICv2 and prints `tick N` once per second.

## Layout

```text
kernel/     boot, vectors, GIC/timer, MMU, UART, libc hooks, main
linker/     QEMU virt linker script (load at 0x40000000)
```
