#!/usr/bin/env python3
"""Write a minimal FDT with /chosen/bootargs=<string> for DaveOS QEMU boots.

QEMU only places the DTB pointer in x0 for kernels it treats as Linux.
DaveOS is an ELF guest, so launchers load this blob at a fixed PA with
`-device loader` and the kernel falls back to that address when x0==0.
"""
from __future__ import annotations

import argparse
import struct
import sys


def align4(n: int) -> int:
    return (n + 3) & ~3


def emit_begin_node(name: bytes) -> bytes:
    body = name + b"\0"
    body += b"\0" * (align4(len(body)) - len(body))
    return struct.pack(">I", 1) + body


def emit_end_node() -> bytes:
    return struct.pack(">I", 2)


def emit_prop(nameoff: int, value: bytes) -> bytes:
    body = value
    pad = b"\0" * (align4(len(body)) - len(body))
    return struct.pack(">III", 3, len(value), nameoff) + body + pad


def build_dtb(bootargs: str) -> bytes:
    strings = bytearray()
    name_offs: dict[str, int] = {}

    def stroff(s: str) -> int:
        if s not in name_offs:
            name_offs[s] = len(strings)
            strings.extend(s.encode("ascii") + b"\0")
        return name_offs[s]

    bootargs_b = bootargs.encode("ascii") + b"\0"
    struct_blob = bytearray()
    struct_blob += emit_begin_node(b"")  # root
    struct_blob += emit_begin_node(b"chosen")
    struct_blob += emit_prop(stroff("bootargs"), bootargs_b)
    struct_blob += emit_end_node()
    struct_blob += emit_end_node()
    struct_blob += struct.pack(">I", 9)  # FDT_END

    off_mem_rsvmap = 40
    rsv = struct.pack(">QQ", 0, 0)  # empty reservation + terminator
    off_struct = align4(off_mem_rsvmap + len(rsv))
    # header is 40 bytes; pad between rsv and struct if needed
    pad_before_struct = b"\0" * (off_struct - (off_mem_rsvmap + len(rsv)))
    off_strings = align4(off_struct + len(struct_blob))
    pad_before_strings = b"\0" * (
        off_strings - (off_struct + len(struct_blob))
    )
    totalsize = off_strings + align4(len(strings))

    header = struct.pack(
        ">IIIIIIIIII",
        0xD00DFEED,  # magic
        totalsize,
        off_struct,
        off_strings,
        off_mem_rsvmap,
        17,  # version
        16,  # last_comp_version
        0,  # boot_cpuid_phys
        align4(len(strings)),
        len(struct_blob),
    )
    assert len(header) == 40
    out = bytearray()
    out += header
    out += rsv
    out += pad_before_struct
    out += struct_blob
    out += pad_before_strings
    out += strings
    out += b"\0" * (align4(len(strings)) - len(strings))
    assert len(out) == totalsize
    return bytes(out)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", required=True, help="output .dtb path")
    ap.add_argument("bootargs", help="contents of /chosen/bootargs")
    args = ap.parse_args()
    data = build_dtb(args.bootargs)
    with open(args.o, "wb") as f:
        f.write(data)
    return 0


if __name__ == "__main__":
    sys.exit(main())
