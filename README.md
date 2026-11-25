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

The first message is printed with a small PL011 driver (`0x09000000` on QEMU
`virt`). DaveCC's `libcaarch64.a` is linked, and `write(2)` is hooked to the
UART so `printf` can be used once RAM is identity-mapped as Normal memory
(with the MMU off, unaligned libc loads fault as Device-nGnRnE).

## Layout

```text
kernel/     boot, UART, libc hooks, main
linker/     QEMU virt linker script (load at 0x40000000)
```
