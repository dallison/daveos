#!/usr/bin/env python3
"""Build a davefs disk image with a Unix-ish layout and /bin ELFs.

On-disk layout must match kernel/fs/davefs.h (512-byte blocks, 64-byte inodes,
8 direct + single/double/triple/quadruple-indirect via parent_ino/triple/quad
on files, multi-block free bitmap, magic DAF2).

Large images are written sparsely: only metadata and file data blocks are
materialized; the host file is truncated to the full volume size.
"""

from __future__ import annotations

import argparse
import os
import struct
import sys

BLOCK = 512
MAGIC = 0x32464144  # 'DAF2'
DIRECT = 8
INDIRECT_PTRS = BLOCK // 4
INODE_SIZE = 64
INODES_PER_BLOCK = BLOCK // INODE_SIZE
BITS_PER_BITMAP_BLOCK = BLOCK * 8
ROOT_INO = 1
NAME_MAX = 28
MAX_FILE_BLOCKS = (
    DIRECT
    + INDIRECT_PTRS
    + INDIRECT_PTRS * INDIRECT_PTRS
    + INDIRECT_PTRS * INDIRECT_PTRS * INDIRECT_PTRS
    + INDIRECT_PTRS * INDIRECT_PTRS * INDIRECT_PTRS * INDIRECT_PTRS
)

S_IFDIR = 0o040000
S_IFCHR = 0o020000
S_IFBLK = 0o060000
S_IFREG = 0o100000

RDEV_CONSOLE = 1
RDEV_RAMDISK = 2
RDEV_TTY = 3


class DaveFsImage:
    def __init__(self, nblocks: int, ninodes: int = 0) -> None:
        if nblocks < 16:
            raise ValueError("nblocks too small")
        self.nblocks = nblocks
        self.bitmap_blocks = (
            nblocks + BITS_PER_BITMAP_BLOCK - 1
        ) // BITS_PER_BITMAP_BLOCK
        if self.bitmap_blocks == 0:
            self.bitmap_blocks = 1
        max_inode_blocks = nblocks - 1 - self.bitmap_blocks - 1
        ninodes_max = max_inode_blocks * INODES_PER_BLOCK
        if ninodes_max < 2:
            raise ValueError("nblocks too small for inodes")
        if ninodes == 0:
            ninodes = max(256, min(ninodes_max, nblocks // 64))
        if ninodes < 2 or ninodes > ninodes_max:
            raise ValueError("ninodes out of range")
        self.ninodes = ninodes
        inode_blocks = (ninodes + INODES_PER_BLOCK - 1) // INODES_PER_BLOCK
        self.inode_start = 1 + self.bitmap_blocks
        self.data_start = self.inode_start + inode_blocks
        if self.data_start >= nblocks:
            raise ValueError("no room for data blocks")
        # Sparse store: block number → BLOCK bytes (absent ⇒ zero).
        self.blocks: dict[int, bytearray] = {}
        self.bitmap = bytearray(self.bitmap_blocks * BLOCK)
        for b in range(self.data_start):
            self._bitmap_set(b)
        self._write_super()
        # Zero inode table blocks so free-inode scans see mode==0.
        for b in range(self.inode_start, self.data_start):
            self._ensure_block(b)
        root = self._empty_inode()
        root["mode"] = S_IFDIR | 0o755
        root["nlink"] = 1
        root["parent_ino"] = ROOT_INO
        self._write_inode(ROOT_INO, root)

    def _ensure_block(self, block: int) -> bytearray:
        if block < 0 or block >= self.nblocks:
            raise IndexError(f"block {block} out of range")
        buf = self.blocks.get(block)
        if buf is None:
            buf = bytearray(BLOCK)
            self.blocks[block] = buf
        return buf

    def _bitmap_set(self, block: int) -> None:
        if block < 0 or block >= self.nblocks:
            raise IndexError(f"bitmap block {block} out of range")
        self.bitmap[block // 8] |= 1 << (block % 8)

    def _bitmap_test(self, block: int) -> bool:
        return bool(self.bitmap[block // 8] & (1 << (block % 8)))

    def _alloc_block(self) -> int:
        for b in range(self.data_start, self.nblocks):
            if not self._bitmap_test(b):
                self._bitmap_set(b)
                self._ensure_block(b)[:] = b"\0" * BLOCK
                return b
        raise RuntimeError("out of blocks")

    def _write_super(self) -> None:
        sb = struct.pack(
            "<IIIIIII9I",
            MAGIC,
            self.nblocks,
            self.ninodes,
            self.inode_start,
            self.data_start,
            ROOT_INO,
            self.bitmap_blocks,
            *([0] * 9),
        )
        self._ensure_block(0)[:] = sb.ljust(BLOCK, b"\0")

    def _empty_inode(self) -> dict:
        return {
            "mode": 0,
            "nlink": 0,
            "size": 0,
            "mtime_ns_lo": 0,
            "direct": [0] * DIRECT,
            "indirect": 0,
            "parent_ino": 0,
            "triple": 0,
            "quad": 0,
        }

    def _pack_inode(self, node: dict) -> bytes:
        return struct.pack(
            "<IIII" + "I" * DIRECT + "IIII",
            node["mode"],
            node["nlink"],
            node["size"],
            node["mtime_ns_lo"],
            *node["direct"],
            node["indirect"],
            node["parent_ino"],
            node.get("triple", 0),
            node.get("quad", 0),
        )

    def _unpack_inode(self, raw: bytes) -> dict:
        vals = struct.unpack("<IIII" + "I" * DIRECT + "IIII", raw)
        return {
            "mode": vals[0],
            "nlink": vals[1],
            "size": vals[2],
            "mtime_ns_lo": vals[3],
            "direct": list(vals[4 : 4 + DIRECT]),
            "indirect": vals[4 + DIRECT],
            "parent_ino": vals[5 + DIRECT],
            "triple": vals[6 + DIRECT],
            "quad": vals[7 + DIRECT],
        }

    def _inode_off(self, ino: int) -> tuple[int, int]:
        block = self.inode_start + ino // INODES_PER_BLOCK
        slot = ino % INODES_PER_BLOCK
        return block, slot * INODE_SIZE

    def _read_inode(self, ino: int) -> dict:
        block, off = self._inode_off(ino)
        buf = self._ensure_block(block)
        return self._unpack_inode(buf[off : off + INODE_SIZE])

    def _write_inode(self, ino: int, node: dict) -> None:
        block, off = self._inode_off(ino)
        buf = self._ensure_block(block)
        buf[off : off + INODE_SIZE] = self._pack_inode(node)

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
        if file_block >= MAX_FILE_BLOCKS:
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
            buf = self._ensure_block(ptr_block)
            ptrs = list(struct.unpack("<" + "I" * INDIRECT_PTRS, buf))
            if ptrs[idx] == 0:
                if not alloc:
                    raise RuntimeError("missing data block")
                ptrs[idx] = self._alloc_block()
                buf[:] = struct.pack("<" + "I" * INDIRECT_PTRS, *ptrs)
            return ptr_block, ptrs[idx]

        idx = file_block - DIRECT
        if idx < INDIRECT_PTRS:
            node["indirect"], phys = map_ptr(node["indirect"], idx)
            return phys

        if (node["mode"] & 0o170000) == S_IFDIR:
            raise RuntimeError("directory too large")
        idx -= INDIRECT_PTRS
        dbl_span = INDIRECT_PTRS * INDIRECT_PTRS
        if idx < dbl_span:
            d1 = idx // INDIRECT_PTRS
            d2 = idx % INDIRECT_PTRS
            if node["parent_ino"] == 0:
                if not alloc:
                    raise RuntimeError("missing dindirect")
                node["parent_ino"] = self._alloc_block()
            top = self._ensure_block(node["parent_ino"])
            top_ptrs = list(struct.unpack("<" + "I" * INDIRECT_PTRS, top))
            mid, phys = map_ptr(top_ptrs[d1], d2)
            if mid != top_ptrs[d1]:
                top_ptrs[d1] = mid
                top[:] = struct.pack("<" + "I" * INDIRECT_PTRS, *top_ptrs)
            return phys

        trpl_span = INDIRECT_PTRS * INDIRECT_PTRS * INDIRECT_PTRS

        def map_triple(trip_root: int, tidx: int) -> tuple[int, int]:
            t1 = tidx // dbl_span
            rem = tidx % dbl_span
            t2 = rem // INDIRECT_PTRS
            t3 = rem % INDIRECT_PTRS
            if trip_root == 0:
                if not alloc:
                    raise RuntimeError("missing tindirect")
                trip_root = self._alloc_block()
            trip = self._ensure_block(trip_root)
            trip_ptrs = list(struct.unpack("<" + "I" * INDIRECT_PTRS, trip))
            if trip_ptrs[t1] == 0:
                if not alloc:
                    raise RuntimeError("missing tindirect L2")
                trip_ptrs[t1] = self._alloc_block()
                trip[:] = struct.pack("<" + "I" * INDIRECT_PTRS, *trip_ptrs)
            mid_blk = self._ensure_block(trip_ptrs[t1])
            mid_ptrs = list(struct.unpack("<" + "I" * INDIRECT_PTRS, mid_blk))
            leaf, phys = map_ptr(mid_ptrs[t2], t3)
            if leaf != mid_ptrs[t2]:
                mid_ptrs[t2] = leaf
                mid_blk[:] = struct.pack("<" + "I" * INDIRECT_PTRS, *mid_ptrs)
            return trip_root, phys

        idx -= dbl_span
        if idx < trpl_span:
            node["triple"], phys = map_triple(node.get("triple", 0), idx)
            return phys

        idx -= trpl_span
        q1 = idx // trpl_span
        qrem = idx % trpl_span
        if node.get("quad", 0) == 0:
            if not alloc:
                raise RuntimeError("missing qindirect")
            node["quad"] = self._alloc_block()
        qtop = self._ensure_block(node["quad"])
        qptrs = list(struct.unpack("<" + "I" * INDIRECT_PTRS, qtop))
        trip, phys = map_triple(qptrs[q1], qrem)
        if trip != qptrs[q1]:
            qptrs[q1] = trip
            qtop[:] = struct.pack("<" + "I" * INDIRECT_PTRS, *qptrs)
        return phys

    def _dir_lookup(self, dir_ino: int, name: str) -> int | None:
        node = self._read_inode(dir_ino)
        nents = node["size"] // 32
        for i in range(nents):
            off = i * 32
            fblk = off // BLOCK
            boff = off % BLOCK
            phys = self._bmap(node, fblk, False)
            buf = self._ensure_block(phys)
            raw = buf[boff : boff + 32]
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
            buf = self._ensure_block(phys)
            ino, _ = struct.unpack("<I28s", buf[boff : boff + 32])
            if ino == 0:
                slot = i
                break
        off = slot * 32
        fblk = off // BLOCK
        boff = off % BLOCK
        phys = self._bmap(node, fblk, True)
        buf = self._ensure_block(phys)
        nm = name.encode().ljust(NAME_MAX, b"\0")
        buf[boff : boff + 32] = struct.pack("<I28s", child_ino, nm)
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
        node["triple"] = 0
        node["size"] = 0
        node["nlink"] = nlink
        # Fast path: allocate and fill whole blocks sequentially.
        pos = 0
        n = len(data)
        while pos < n:
            fblk = pos // BLOCK
            boff = pos % BLOCK
            chunk = min(BLOCK - boff, n - pos)
            phys = self._bmap(node, fblk, True)
            buf = self._ensure_block(phys)
            if boff == 0 and chunk == BLOCK:
                buf[:] = data[pos : pos + BLOCK]
            else:
                buf[boff : boff + chunk] = data[pos : pos + chunk]
            pos += chunk
        node["size"] = n
        self._write_inode(ino, node)
        return ino

    def finish(self, path: str) -> int:
        """Write a sparse image of size nblocks*BLOCK; return logical size."""
        self._write_super()
        for i in range(self.bitmap_blocks):
            self._ensure_block(1 + i)[:] = self.bitmap[
                i * BLOCK : (i + 1) * BLOCK
            ]

        logical = self.nblocks * BLOCK
        os.makedirs(os.path.dirname(os.path.abspath(path)) or ".", exist_ok=True)
        with open(path, "wb") as f:
            f.truncate(logical)
            for bno in sorted(self.blocks):
                f.seek(bno * BLOCK)
                f.write(self.blocks[bno])
        return logical


def install_path(img: DaveFsImage, dest: str, data: bytes, mode: int = 0o644) -> None:
    """Create parent dirs under / and write dest (e.g. etc/passwd)."""
    parts = [p for p in dest.split("/") if p]
    if not parts:
        raise ValueError(f"bad dest {dest!r}")
    parent = ROOT_INO
    for comp in parts[:-1]:
        img.mkdir(parent, comp)
        nxt = img._dir_lookup(parent, comp)
        if nxt is None:
            raise RuntimeError(f"mkdir failed for {comp} under {dest}")
        parent = nxt
    img.write_file(parent, parts[-1], data, mode)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("-o", "--output", required=True)
    ap.add_argument(
        "--blocks",
        type=int,
        default=2097152,
        help="512-byte blocks (default 1GiB)",
    )
    ap.add_argument(
        "--ninodes",
        type=int,
        default=0,
        help="inode table size (0 = scale with --blocks to fit the volume)",
    )
    ap.add_argument(
        "--bin",
        action="append",
        default=[],
        metavar="NAME=PATH",
        help="Install ELF into /bin/NAME (or /sbin/NAME for sbin/NAME) from PATH (repeatable)",
    )
    ap.add_argument(
        "--file",
        action="append",
        default=[],
        metavar="DEST=PATH",
        help="Install host file at DEST under / (e.g. etc/passwd=./passwd)",
    )
    ap.add_argument(
        "--tree",
        action="append",
        default=[],
        metavar="DEST=DIR",
        help="Recursively install host DIR under DEST (e.g. usr/include=./include)",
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
    img.mkdir(ROOT_INO, "root")
    img.mkdir(ROOT_INO, "home")
    home_ino = img._dir_lookup(ROOT_INO, "home")
    assert home_ino is not None
    img.mkdir(home_ino, "dallison")
    img.mkdir(ROOT_INO, "etc")
    img.mkdir(ROOT_INO, "usr")
    etc_ino = img._dir_lookup(ROOT_INO, "etc")
    assert etc_ino is not None
    img.mkdir(etc_ino, "init.d")
    initd_ino = img._dir_lookup(etc_ino, "init.d")
    assert initd_ino is not None
    # Temporary shell-based boot (adastra will replace this).
    img.write_file(
        initd_ino,
        "rcS",
        (
            b"#!/bin/sh\n"
            b"# Temporary DaveOS boot script (SysV-ish). "
            b"Replaced by adastra later.\n"
            b"/sbin/getty /dev/console\n"
        ),
        0o755,
    )
    # Default account databases (overridable via --file).
    install_path(
        img,
        "etc/passwd",
        (
            b"root:x:0:0:root:/root:/bin/sh\n"
            b"daemon:x:1:1:daemon:/:/bin/false\n"
            b"dallison:x:1000:1000:Dave Allison:/home/dallison:/bin/sh\n"
            b"nobody:x:65534:65534:nobody:/nonexistent:/bin/false\n"
        ),
        0o644,
    )
    install_path(
        img,
        "etc/group",
        (
            b"root:x:0:\n"
            b"daemon:x:1:\n"
            b"dallison:x:1000:\n"
            b"sudo:x:27:dallison\n"
            b"nobody:x:65534:\n"
        ),
        0o644,
    )
    install_path(
        img,
        "etc/shadow",
        (
            b"root:*:19755:0:99999:7:::\n"
            b"daemon:*:19755:0:99999:7:::\n"
            b"dallison::19755:0:99999:7:::\n"
            b"nobody:*:19755:0:99999:7:::\n"
        ),
        0o600,
    )
    install_path(img, "etc/shells", b"/bin/sh\n/bin/bash\n", 0o644)
    install_path(
        img,
        "etc/sudoers",
        (
            b"root ALL=(ALL) ALL\n"
            b"dallison ALL=(ALL) NOPASSWD: ALL\n"
        ),
        0o440,
    )
    for item in args.file:
        if "=" not in item:
            print(f"bad --file {item!r}, expected DEST=PATH", file=sys.stderr)
            return 2
        dest, path = item.split("=", 1)
        with open(path, "rb") as f:
            data = f.read()
        base = dest.rsplit("/", 1)[-1]
        mode = 0o644
        if base == "shadow":
            mode = 0o600
        elif base == "sudoers":
            mode = 0o440
        elif base == "rcS":
            mode = 0o755
        install_path(img, dest, data, mode)
    for item in args.tree:
        if "=" not in item:
            print(f"bad --tree {item!r}, expected DEST=DIR", file=sys.stderr)
            return 2
        dest, root = item.split("=", 1)
        if not os.path.isdir(root):
            print(f"--tree source not a directory: {root}", file=sys.stderr)
            return 2
        dest = dest.strip("/")
        for dirpath, dirnames, filenames in os.walk(root):
            rel = os.path.relpath(dirpath, root)
            for name in filenames:
                host = os.path.join(dirpath, name)
                if rel == ".":
                    guest = f"{dest}/{name}" if dest else name
                else:
                    guest = f"{dest}/{rel}/{name}" if dest else f"{rel}/{name}"
                guest = guest.replace("\\", "/")
                with open(host, "rb") as f:
                    data = f.read()
                mode = 0o755 if os.access(host, os.X_OK) else 0o644
                install_path(img, guest, data, mode)
    dev = img._dir_lookup(ROOT_INO, "dev")
    assert dev is not None
    img.create_special(dev, "console", S_IFCHR | 0o666, RDEV_CONSOLE)
    img.create_special(dev, "tty", S_IFCHR | 0o666, RDEV_TTY)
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
            #     lib/modules/demo.ko → /lib/modules/demo.ko
            #     demo/ptrace_demo → /bin/demo/ptrace_demo
            dirname, base = name.rsplit("/", 1)
            if dirname == "lib":
                parent = lib_ino
            elif dirname == "lib/modules":
                mods = img._dir_lookup(lib_ino, "modules")
                if mods is None:
                    mods = img.mkdir(lib_ino, "modules")
                parent = mods
            elif dirname == "demo":
                demo = img._dir_lookup(bin_ino, "demo")
                if demo is None:
                    demo = img.mkdir(bin_ino, "demo")
                parent = demo
            elif dirname == "sbin":
                sbin = img._dir_lookup(ROOT_INO, "sbin")
                if sbin is None:
                    sbin = img.mkdir(ROOT_INO, "sbin")
                parent = sbin
            else:
                print(f"unsupported --bin dir {dirname!r}", file=sys.stderr)
                return 2
        elif base.endswith(".so") or base.endswith(".ko"):
            parent = lib_ino if base.endswith(".so") else parent
            if base.endswith(".ko"):
                mods = img._dir_lookup(lib_ino, "modules")
                if mods is None:
                    mods = img.mkdir(lib_ino, "modules")
                parent = mods
        mode = 0o4755 if base in ("sudo", "su", "passwd") else 0o755
        img.write_file(parent, base, data, mode)
    img.write_file(ROOT_INO, "msg", b"vfs hello\n", 0o644)

    size = img.finish(args.output)
    print(
        f"wrote {args.output} (logical {size} bytes, "
        f"{img.bitmap_blocks} bitmap blocks, {len(args.bin)} bins)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
