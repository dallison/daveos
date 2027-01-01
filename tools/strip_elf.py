#!/usr/bin/env python3
"""Strip non-allocated sections (.symtab, .strtab, .debug_*, etc.) from an ELF64 LE image.

Preserves all PT_LOAD / PT_PHDR segments and SHF_ALLOC section headers so the
resulting binary runs identically and remains inspectable with readelf -S.
"""

from __future__ import annotations

import struct
import sys

PT_LOAD = 1
SHF_ALLOC = 0x2
SHT_NOBITS = 8
SHT_STRTAB = 3


def strip_elf_bytes(data: bytearray | bytes) -> bytes:
  if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
    raise ValueError("expected ELF64 LE")

  e_phoff, e_shoff = struct.unpack_from("<QQ", data, 32)
  e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from(
      "<HHHHH", data, 54
  )

  max_end = max(64, e_phoff + e_phentsize * e_phnum)
  for i in range(e_phnum):
    off = e_phoff + i * e_phentsize
    p_type, _flags, p_offset, _vaddr, _paddr, p_filesz = struct.unpack_from(
        "<IIQQQQ", data, off
    )
    if p_type == PT_LOAD:
      max_end = max(max_end, p_offset + p_filesz)

  out = bytearray(data[:max_end])

  if e_shoff == 0 or e_shnum == 0 or e_shstrndx >= e_shnum:
    struct.pack_into("<Q", out, 40, 0)
    struct.pack_into("<HHH", out, 58, 64, 0, 0)
    return bytes(out)

  shdrs = [
      list(struct.unpack_from("<IIQQQQIIQQ", data, e_shoff + i * e_shentsize))
      for i in range(e_shnum)
  ]
  str_off = shdrs[e_shstrndx][4]
  str_sz = shdrs[e_shstrndx][5]
  shstr = data[str_off : str_off + str_sz]

  def sec_name(off: int) -> bytes:
    end = shstr.index(b"\0", off)
    return bytes(shstr[off:end])

  kept: list[tuple[bytes, list[int]]] = [(b"", [0] * 10)]
  for i in range(1, e_shnum):
    s = shdrs[i]
    if s[2] & SHF_ALLOC:
      if s[1] != SHT_NOBITS and s[4] + s[5] > max_end:
        continue
      kept.append((sec_name(s[0]), list(s)))

  new_shstr = bytearray(b"\0")
  new_shdrs: list[list[int]] = []
  for name, s in kept:
    if name:
      s[0] = len(new_shstr)
      new_shstr.extend(name + b"\0")
    else:
      s[0] = 0
    # Clear sh_link / sh_info pointing to stripped sections (e.g. .symtab).
    s[6] = 0
    s[7] = 0
    new_shdrs.append(s)

  shstr_name_off = len(new_shstr)
  new_shstr.extend(b".shstrtab\0")

  shstr_file_off = len(out)
  out.extend(new_shstr)
  while len(out) % 8 != 0:
    out.append(0)

  new_shstrndx = len(new_shdrs)
  new_shdrs.append(
      [shstr_name_off, SHT_STRTAB, 0, 0, shstr_file_off, len(new_shstr), 0, 0, 1, 0]
  )

  new_shoff = len(out)
  for s in new_shdrs:
    out.extend(struct.pack("<IIQQQQIIQQ", *s))

  struct.pack_into("<Q", out, 40, new_shoff)
  struct.pack_into("<HHH", out, 58, 64, len(new_shdrs), new_shstrndx)
  return bytes(out)


def main() -> int:
  if len(sys.argv) != 3:
    print(f"usage: {sys.argv[0]} in.elf out.elf", file=sys.stderr)
    return 2
  with open(sys.argv[1], "rb") as f:
    src = f.read()
  stripped = strip_elf_bytes(src)
  with open(sys.argv[2], "wb") as f:
    f.write(stripped)
  return 0


if __name__ == "__main__":
  raise SystemExit(main())
