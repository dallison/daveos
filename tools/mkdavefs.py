#!/usr/bin/env python3
"""Build a davefs disk image with a Unix-ish layout and /bin ELFs.

On-disk layout must match kernel/davefs.h (512-byte blocks, 64-byte inodes,
10 direct + single-indirect + double-indirect via parent_ino on files).
"""

from __future__ import annotations

import argparse
import os
import struct
import sys

BLOCK = 512
MAGIC = 0x53464144  # 'DAFS'
DIRECT = 10
INDIRECT_PTRS = BLOCK // 4
INODE_SIZE = 64
INODES_PER_BLOCK = BLOCK // INODE_SIZE
ROOT_INO = 1
NAME_MAX = 28

S_IFDIR = 0o040000
S_IFCHR = 0o020000
S_IFBLK = 0o060000
S_IFREG = 0o100000

RDEV_CONSOLE = 1
RDEV_RAMDISK = 2


class DaveFsImage:
    def __init__(self, nblocks: int, ninodes: int = 256) -> None:
        if nblocks < 16:
            raise ValueError("nblocks too small")
        if ninodes < 2 or ninodes > 512:
            raise ValueError("ninodes out of range")
        self.nblocks = nblocks
        self.ninodes = ninodes
        inode_blocks = (ninodes + INODES_PER_BLOCK - 1) // INODES_PER_BLOCK
        self.inode_start = 2
        self.data_start = self.inode_start + inode_blocks
        if self.data_start >= nblocks:
            raise ValueError("no room for data blocks")
        self.data = bytearray(nblocks * BLOCK)
        self.bitmap = bytearray(BLOCK)
        for b in range(self.data_start):
            self._bitmap_set(b)
        self._write_super()
        root = self._empty_inode()
        root["mode"] = S_IFDIR | 0o755
        root["nlink"] = 1
        root["parent_ino"] = ROOT_INO
        self._write_inode(ROOT_INO, root)

    def _bitmap_set(self, block: int) -> None:
        self.bitmap[block // 8] |= 1 << (block % 8)

    def _bitmap_test(self, block: int) -> bool:
        return bool(self.bitmap[block // 8] & (1 << (block % 8)))

    def _alloc_block(self) -> int:
        for b in range(self.data_start, self.nblocks):
            if not self._bitmap_test(b):
                self._bitmap_set(b)
                off = b * BLOCK
                self.data[off : off + BLOCK] = b"\0" * BLOCK
                return b
        raise RuntimeError("out of blocks")

    def _write_super(self) -> None:
        sb = struct.pack(
            "<IIIIII10I",
            MAGIC,
            self.nblocks,
            self.ninodes,
            self.inode_start,
            self.data_start,
            ROOT_INO,
            *([0] * 10),
        )
        self.data[0:BLOCK] = sb.ljust(BLOCK, b"\0")

    def _empty_inode(self) -> dict:
        return {
            "mode": 0,
            "nlink": 0,
            "size": 0,
            "mtime_ns_lo": 0,
            "direct": [0] * DIRECT,
            "indirect": 0,
            "parent_ino": 0,
        }

    def _pack_inode(self, node: dict) -> bytes:
        return struct.pack(
            "<IIII" + "I" * DIRECT + "II",
            node["mode"],
            node["nlink"],
            node["size"],
            node["mtime_ns_lo"],
            *node["direct"],
            node["indirect"],
            node["parent_ino"],
        )

    def _unpack_inode(self, raw: bytes) -> dict:
        vals = struct.unpack("<IIII" + "I" * DIRECT + "II", raw)
        return {
            "mode": vals[0],
            "nlink": vals[1],
            "size": vals[2],
            "mtime_ns_lo": vals[3],
            "direct": list(vals[4 : 4 + DIRECT]),
            "indirect": vals[4 + DIRECT],
            "parent_ino": vals[5 + DIRECT],
        }

    def _inode_off(self, ino: int) -> int:
        block = self.inode_start + ino // INODES_PER_BLOCK
        slot = ino % INODES_PER_BLOCK
        return block * BLOCK + slot * INODE_SIZE

    def _read_inode(self, ino: int) -> dict:
        off = self._inode_off(ino)
        return self._unpack_inode(self.data[off : off + INODE_SIZE])

    def _write_inode(self, ino: int, node: dict) -> None:
        off = self._inode_off(ino)
        self.data[off : off + INODE_SIZE] = self._pack_inode(node)

    def _alloc_inode(self, mode: int) -> int:
        for ino in range(1, self.ninodes):
            node = self._read_inode(ino)
            if node["mode"] == 0:
                node = self._empty_inode()
                node["mode"] = mode
                self._write_inode(ino, node)
                return ino
        raise RuntimeError("out of inodes")

    def _bmap(self, node: dict, file_block: int, alloc: bool) -> int:
        max_blocks = DIRECT + INDIRECT_PTRS + INDIRECT_PTRS * INDIRECT_PTRS
        if file_block >= max_blocks:
            raise RuntimeError("file too large")
        if file_block < DIRECT:
            if node["direct"][file_block] == 0:
                if not alloc:
                    raise RuntimeError("missing block")
                node["direct"][file_block] = self._alloc_block()
            return node["direct"][file_block]

        def map_ptr(ptr_block: int, idx: int) -> tuple[int, int]:
            if ptr_block == 0:
                if not alloc:
                    raise RuntimeError("missing ptr block")
                ptr_block = self._alloc_block()
            off = ptr_block * BLOCK
            ptrs = list(struct.unpack("<" + "I" * INDIRECT_PTRS, self.data[off : off + BLOCK]))
            if ptrs[idx] == 0:
                if not alloc:
                    raise RuntimeError("missing data block")
                ptrs[idx] = self._alloc_block()
                self.data[off : off + BLOCK] = struct.pack("<" + "I" * INDIRECT_PTRS, *ptrs)
            return ptr_block, ptrs[idx]

        idx = file_block - DIRECT
        if idx < INDIRECT_PTRS:
            node["indirect"], phys = map_ptr(node["indirect"], idx)
            return phys

        if (node["mode"] & 0o170000) == S_IFDIR:
            raise RuntimeError("directory too large")
        idx -= INDIRECT_PTRS
        d1 = idx // INDIRECT_PTRS
        d2 = idx % INDIRECT_PTRS
        if node["parent_ino"] == 0:
            if not alloc:
                raise RuntimeError("missing dindirect")
            node["parent_ino"] = self._alloc_block()
        top_off = node["parent_ino"] * BLOCK
        top = list(
            struct.unpack("<" + "I" * INDIRECT_PTRS, self.data[top_off : top_off + BLOCK])
        )
        mid, phys = map_ptr(top[d1], d2)
        if mid != top[d1]:
            top[d1] = mid
            self.data[top_off : top_off + BLOCK] = struct.pack(
                "<" + "I" * INDIRECT_PTRS, *top
            )
        return phys

    def _dir_lookup(self, dir_ino: int, name: str) -> int | None:
        node = self._read_inode(dir_ino)
        nents = node["size"] // 32
        for i in range(nents):
            off = i * 32
            fblk = off // BLOCK
            boff = off % BLOCK
            phys = self._bmap(node, fblk, False)
            raw = self.data[phys * BLOCK + boff : phys * BLOCK + boff + 32]
            ino, nm = struct.unpack("<I28s", raw)
            if ino == 0:
                continue
            n = nm.split(b"\0", 1)[0].decode()
            if n == name:
                return ino
        return None

    def _dir_add(self, dir_ino: int, name: str, child_ino: int) -> None:
        if len(name.encode()) >= NAME_MAX:
            raise ValueError(f"name too long: {name}")
        if self._dir_lookup(dir_ino, name) is not None:
            raise FileExistsError(name)
        node = self._read_inode(dir_ino)
        nents = node["size"] // 32
        slot = nents
        for i in range(nents):
            off = i * 32
            fblk = off // BLOCK
            boff = off % BLOCK
            phys = self._bmap(node, fblk, False)
            raw = self.data[phys * BLOCK + boff : phys * BLOCK + boff + 32]
            ino, _ = struct.unpack("<I28s", raw)
            if ino == 0:
                slot = i
                break
        off = slot * 32
        fblk = off // BLOCK
        boff = off % BLOCK
        phys = self._bmap(node, fblk, True)
        nm = name.encode().ljust(NAME_MAX, b"\0")
        self.data[phys * BLOCK + boff : phys * BLOCK + boff + 32] = struct.pack(
            "<I28s", child_ino, nm
        )
        new_size = (slot + 1) * 32
        if new_size > node["size"]:
            node["size"] = new_size
        self._write_inode(dir_ino, node)
        child = self._read_inode(child_ino)
        child["nlink"] += 1
        self._write_inode(child_ino, child)

    def mkdir(self, parent: int, name: str) -> int:
        existing = self._dir_lookup(parent, name)
        if existing is not None:
            return existing
        ino = self._alloc_inode(S_IFDIR | 0o755)
        node = self._read_inode(ino)
        node["parent_ino"] = parent
        self._write_inode(ino, node)
        self._dir_add(parent, name, ino)
        return ino

    def create_special(self, parent: int, name: str, mode: int, rdev: int) -> int:
        existing = self._dir_lookup(parent, name)
        if existing is not None:
            return existing
        ino = self._alloc_inode(mode)
        node = self._read_inode(ino)
        node["direct"][0] = rdev
        self._write_inode(ino, node)
        self._dir_add(parent, name, ino)
        return ino

    def write_file(self, parent: int, name: str, data: bytes, mode: int = 0o755) -> int:
        existing = self._dir_lookup(parent, name)
        if existing is not None:
            ino = existing
        else:
            ino = self._alloc_inode(S_IFREG | (mode & 0o7777))
            self._dir_add(parent, name, ino)
        node = self._read_inode(ino)
        nlink = node["nlink"]
        node["mode"] = S_IFREG | (mode & 0o7777)
        # Reset extents for overwrite of existing (fresh images only write once).
        node["direct"] = [0] * DIRECT
        node["indirect"] = 0
        node["parent_ino"] = 0
        node["size"] = 0
        node["nlink"] = nlink
        pos = 0
        while pos < len(data):
            fblk = pos // BLOCK
            boff = pos % BLOCK
            chunk = min(BLOCK - boff, len(data) - pos)
            phys = self._bmap(node, fblk, True)
            off = phys * BLOCK + boff
            self.data[off : off + chunk] = data[pos : pos + chunk]
            pos += chunk
        node["size"] = len(data)
        self._write_inode(ino, node)
        return ino

    def finish(self) -> bytes:
        self.data[BLOCK : 2 * BLOCK] = self.bitmap
        self._write_super()
        return bytes(self.data)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("-o", "--output", required=True)
    ap.add_argument("--blocks", type=int, default=8192, help="512-byte blocks (default 4MiB)")
    ap.add_argument("--ninodes", type=int, default=256)
    ap.add_argument(
        "--bin",
        action="append",
        default=[],
        metavar="NAME=PATH",
        help="Install ELF into /bin/NAME from PATH (repeatable)",
    )
    ap.add_argument(
        "--with-ramdisk-dev",
        action="store_true",
        help="Create /dev/ramdisk (for images meant as virtio root)",
    )
    args = ap.parse_args()

    img = DaveFsImage(args.blocks, args.ninodes)
    img.mkdir(ROOT_INO, "dev")
    img.mkdir(ROOT_INO, "bin")
    img.mkdir(ROOT_INO, "lib")
    img.mkdir(ROOT_INO, "tmp")
    img.mkdir(ROOT_INO, "ramdisk")
    dev = img._dir_lookup(ROOT_INO, "dev")
    assert dev is not None
    img.create_special(dev, "console", S_IFCHR | 0o666, RDEV_CONSOLE)
    if args.with_ramdisk_dev:
        img.create_special(dev, "ramdisk", S_IFBLK | 0o666, RDEV_RAMDISK)
    bin_ino = img._dir_lookup(ROOT_INO, "bin")
    lib_ino = img._dir_lookup(ROOT_INO, "lib")
    assert bin_ino is not None
    assert lib_ino is not None
    for item in args.bin:
        if "=" not in item:
            print(f"bad --bin {item!r}, expected NAME=PATH", file=sys.stderr)
            return 2
        name, path = item.split("=", 1)
        with open(path, "rb") as f:
            data = f.read()
        parent = bin_ino
        base = name
        if "/" in name:
            # e.g. lib/libplug.so → /lib/libplug.so
            dirname, base = name.rsplit("/", 1)
            if dirname == "lib":
                parent = lib_ino
            else:
                print(f"unsupported --bin dir {dirname!r}", file=sys.stderr)
                return 2
        elif base.endswith(".so"):
            parent = lib_ino
        img.write_file(parent, base, data, 0o755)
    img.write_file(ROOT_INO, "msg", b"vfs hello\n", 0o644)

    out = img.finish()
    os.makedirs(os.path.dirname(os.path.abspath(args.output)) or ".", exist_ok=True)
    with open(args.output, "wb") as f:
        f.write(out)
    print(f"wrote {args.output} ({len(out)} bytes, {len(args.bin)} bins)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
