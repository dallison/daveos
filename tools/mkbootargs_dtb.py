#!/usr/bin/env python3
"""Write a minimal FDT with /chosen/bootargs and optional /memory for DaveOS.

QEMU only places the DTB pointer in x0 for kernels it treats as Linux.
DaveOS is an ELF guest, so launchers load this blob at a fixed PA with
`-device loader` and the kernel falls back to that address when x0==0.

When --ram-mb is set, a memory@40000000 node is emitted so PhysMem can size
PMM beyond the legacy 1 GiB MMU window (qemu-virt RAM base 0x40000000).
"""
from __future__ import annotations

import argparse
import os
import re
import struct
import sys

# Match plat/qemu-virt/board.h BOARD_RAM_BASE_PHYS.
RAM_BASE = 0x40000000
TERM_RE = re.compile(r"^[A-Za-z0-9._+-]{1,32}$")


def host_term() -> str | None:
    """TERM of the host terminal that launched QEMU, if it is a usable name."""
    term = os.environ.get("TERM", "").strip()
    if term == "" or term == "dumb":
        return None
    if TERM_RE.fullmatch(term) is None:
        return None
    return term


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


def build_dtb(bootargs: str, ram_mb: int | None, rng_seed: bytes | None = None) -> bytes:
    strings = bytearray()
    name_offs: dict[str, int] = {}

    def stroff(s: str) -> int:
        if s not in name_offs:
            name_offs[s] = len(strings)
            strings.extend(s.encode("ascii") + b"\0")
        return name_offs[s]

    if ram_mb is not None and ram_mb > 0:
        token = f"daveos.ram_mb={ram_mb}"
        if token not in bootargs.split():
            bootargs = f"{bootargs} {token}".strip()

    bootargs_b = bootargs.encode("ascii") + b"\0"
    struct_blob = bytearray()
    struct_blob += emit_begin_node(b"")  # root
    struct_blob += emit_prop(stroff("#address-cells"), struct.pack(">I", 2))
    struct_blob += emit_prop(stroff("#size-cells"), struct.pack(">I", 2))
    struct_blob += emit_begin_node(b"chosen")
    struct_blob += emit_prop(stroff("bootargs"), bootargs_b)
    if rng_seed is not None:
        # Host entropy for the kernel RNG (getrandom, AT_RANDOM).
        struct_blob += emit_prop(stroff("rng-seed"), rng_seed)
    struct_blob += emit_end_node()
    if ram_mb is not None and ram_mb > 0:
        size = ram_mb * 1024 * 1024
        # reg = <0x0 base_hi_lo  0x0 size_hi_lo> with #address/#size-cells=2
        reg = struct.pack(">IIII", 0, RAM_BASE, size >> 32, size & 0xFFFFFFFF)
        struct_blob += emit_begin_node(f"memory@{RAM_BASE:x}".encode("ascii"))
        struct_blob += emit_prop(stroff("device_type"), b"memory\0")
        struct_blob += emit_prop(stroff("reg"), reg)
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
    ap.add_argument(
        "--rng-seed-from-host",
        action="store_true",
        help="add /chosen/rng-seed with 64 bytes from the host CSPRNG (fresh each launch)",
    )
    ap.add_argument(
        "--ram-mb",
        type=int,
        default=None,
        help="guest RAM size in MiB (memory@ node + daveos.ram_mb=)",
    )
    ap.add_argument("bootargs", help="contents of /chosen/bootargs")
    args = ap.parse_args()
    bootargs = args.bootargs
    term = host_term()
    if term is not None and "daveos.term=" not in bootargs.split():
        bootargs = f"{bootargs} daveos.term={term}".strip()
    rng_seed = os.urandom(64) if args.rng_seed_from_host else None
    data = build_dtb(bootargs, args.ram_mb, rng_seed)
    with open(args.o, "wb") as f:
        f.write(data)
    return 0


if __name__ == "__main__":
    sys.exit(main())
