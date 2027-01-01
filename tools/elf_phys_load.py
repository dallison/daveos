#!/usr/bin/env python3
"""Rewrite AArch64 ELF load addresses for QEMU physical -kernel load.

DaveOS links in the TTBR1 high half (vaddr = KERNEL_VA_BASE + paddr).
QEMU needs p_paddr / e_entry in the physical RAM window so the image is
copied to 0x40000000 and the CPU starts with MMU off at the physical entry.
"""

from __future__ import annotations

import struct
import sys

from strip_elf import strip_elf_bytes

KERNEL_VA_BASE = 0xFFFFFF8000000000


def main() -> int:
  if len(sys.argv) != 3:
    print(f"usage: {sys.argv[0]} in.elf out.elf", file=sys.stderr)
    return 2

  data = bytearray(open(sys.argv[1], "rb").read())
  if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
    print("expected ELF64 LE", file=sys.stderr)
    return 1

  e_entry, e_phoff = struct.unpack_from("<QQ", data, 24)
  e_phentsize, e_phnum = struct.unpack_from("<HH", data, 54)

  if e_entry >= KERNEL_VA_BASE:
    struct.pack_into("<Q", data, 24, e_entry - KERNEL_VA_BASE)

  for i in range(e_phnum):
    off = e_phoff + i * e_phentsize
    p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = (
        struct.unpack_from("<IIQQQQQQ", data, off)
    )
    if p_type not in (1, 6):  # PT_LOAD, PT_PHDR
      continue
    if p_vaddr >= KERNEL_VA_BASE:
      p_paddr = p_vaddr - KERNEL_VA_BASE
      struct.pack_into(
          "<IIQQQQQQ",
          data,
          off,
          p_type,
          p_flags,
          p_offset,
          p_vaddr,
          p_paddr,
          p_filesz,
          p_memsz,
          p_align,
      )

  open(sys.argv[2], "wb").write(strip_elf_bytes(data))
  return 0


if __name__ == "__main__":
  raise SystemExit(main())
