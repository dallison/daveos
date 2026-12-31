#!/usr/bin/env python3
"""Build an ext4 disk image (extents + JBD2 journal) for DaveOS.

On-disk layout matches kernel/fs/ext4.h: 4 KiB blocks, 256-byte inodes,
EXT4_FEATURE_INCOMPAT_FILETYPE|EXTENTS, HAS_JOURNAL, sparse_super +
large_file + extra_isize. Images are written sparsely.
"""

from __future__ import annotations

import argparse
import os
import struct
import sys
import time

BLOCK_SIZE = 4096
SECTOR = 512
SUPER_OFFSET = 1024
MAGIC = 0xEF53
ROOT_INO = 2
FIRST_INO = 11
INODE_SIZE = 256
DESC_SIZE = 32
EXT_MAGIC = 0xF30A
EXTENTS_FL = 0x00080000

FEATURE_COMPAT = 0x0004  # HAS_JOURNAL
FEATURE_INCOMPAT = 0x0002 | 0x0040  # FILETYPE | EXTENTS
FEATURE_RO_COMPAT = 0x0001 | 0x0002 | 0x0040  # SPARSE_SUPER | LARGE_FILE | EXTRA_ISIZE
JOURNAL_INO = 8
JBD2_MAGIC = 0xC03B3998

FT_REG = 1
FT_DIR = 2
FT_CHR = 3
FT_BLK = 4
FT_SYMLINK = 7

S_IFDIR = 0o040000
S_IFCHR = 0o020000
S_IFBLK = 0o060000
S_IFREG = 0o100000
S_IFLNK = 0o120000

RDEV_CONSOLE = 1
RDEV_RAMDISK = 2
RDEV_TTY = 3
RDEV_NULL = 4

# Paths preserved across --merge-from (user data + local account DB).
DEFAULT_KEEP = (
    "home",
    "etc/passwd",
    "etc/group",
    "etc/shadow",
    "etc/sudoers",
    "etc/shells",
)


def add_driver_accounts(path: str, local: bytes, shipped: bytes) -> bytes:
    """Append missing reserved driver rows without replacing local accounts."""
    rows = local.splitlines()
    additions = []
    for row in shipped.splitlines():
        if not row.startswith(b"drv-"):
            continue
        fields = row.split(b":")
        for existing in rows:
            if existing == row:
                continue
            other = existing.split(b":")
            conflict = other[0] == fields[0]
            if path == "etc/passwd" and len(other) >= 4:
                conflict |= fields[2] in other[2:4]
            if path == "etc/group" and len(other) >= 3:
                conflict |= fields[2] == other[2]
            if conflict:
                raise ValueError(f"{path}: local account conflicts with {fields[0].decode()}")
        if row not in rows:
            additions.append(row)
    if not additions:
        return local
    separator = b"\n" if local and not local.endswith(b"\n") else b""
    return local + separator + b"\n".join(additions) + b"\n"


def dirent_rec_len(name_len: int) -> int:
    return (8 + name_len + 3) & ~3


class Ext4Image:
    def __init__(self, nsectors: int, ninodes: int = 0) -> None:
        if nsectors < 64:
            raise ValueError("nsectors too small")
        self.nsectors = nsectors
        self.nblocks = nsectors // (BLOCK_SIZE // SECTOR)
        if self.nblocks < 16:
            raise ValueError("too few filesystem blocks")

        self.blocks_per_group = min(BLOCK_SIZE * 8, self.nblocks)
        self.num_groups = (self.nblocks + self.blocks_per_group - 1) // self.blocks_per_group
        inodes_per_block = BLOCK_SIZE // INODE_SIZE
        if ninodes == 0:
            ninodes = max(64, min(8192 * self.num_groups, self.nblocks // 4))
        self.inodes_per_group = (
            (ninodes + self.num_groups - 1) // self.num_groups
        )
        self.inodes_per_group = (
            (self.inodes_per_group + inodes_per_block - 1) // inodes_per_block
        ) * inodes_per_block
        if self.inodes_per_group < inodes_per_block:
            self.inodes_per_group = inodes_per_block
        self.ninodes = self.inodes_per_group * self.num_groups
        self.inode_table_blocks = self.inodes_per_group // inodes_per_block
        self.gdt_blocks = (self.num_groups * DESC_SIZE + BLOCK_SIZE - 1) // BLOCK_SIZE

        self.blocks: dict[int, bytearray] = {}
        self.free_blocks = 0
        self.free_inodes = 0
        self.next_ino_hint = FIRST_INO
        self.alloc_hint = 0
        self._fh: object | None = None
        self._path: str | None = None
        self.has_journal = False

        self._init_metadata()
        self._create_root()
        self._create_journal()

    @classmethod
    def open(cls, path: str) -> "Ext4Image":
        """Open an existing sparse ext4 image for in-place updates."""
        size = os.path.getsize(path)
        if size < SUPER_OFFSET + 1024 or size % SECTOR != 0:
            raise ValueError(f"bad image size: {size}")
        with open(path, "rb") as f:
            f.seek(SUPER_OFFSET)
            sb = f.read(1024)
        magic = struct.unpack_from("<H", sb, 0x38)[0]
        if magic != MAGIC:
            raise ValueError(f"not an ext4 image (magic=0x{magic:x})")
        ninodes = struct.unpack_from("<I", sb, 0x00)[0]
        nblocks = struct.unpack_from("<I", sb, 0x04)[0]
        free_blocks = struct.unpack_from("<I", sb, 0x0C)[0]
        free_inodes = struct.unpack_from("<I", sb, 0x10)[0]
        log_bs = struct.unpack_from("<I", sb, 0x18)[0]
        if (1024 << log_bs) != BLOCK_SIZE:
            raise ValueError("unsupported block size")
        blocks_per_group = struct.unpack_from("<I", sb, 0x20)[0]
        inodes_per_group = struct.unpack_from("<I", sb, 0x28)[0]
        inode_size = struct.unpack_from("<H", sb, 0x58)[0]
        if inode_size != INODE_SIZE:
            raise ValueError("unsupported inode size")

        img = object.__new__(cls)
        img.nsectors = size // SECTOR
        img.nblocks = nblocks
        img.blocks_per_group = blocks_per_group
        img.num_groups = (nblocks + blocks_per_group - 1) // blocks_per_group
        img.inodes_per_group = inodes_per_group
        img.ninodes = ninodes
        img.inode_table_blocks = inodes_per_group // (BLOCK_SIZE // INODE_SIZE)
        img.gdt_blocks = (img.num_groups * DESC_SIZE + BLOCK_SIZE - 1) // BLOCK_SIZE
        img.blocks = {}
        img.free_blocks = free_blocks
        img.free_inodes = free_inodes
        img.next_ino_hint = FIRST_INO
        img.alloc_hint = 0
        img._fh = open(path, "rb")
        img._path = path
        compat = struct.unpack_from("<I", sb, 0x5C)[0]
        img.has_journal = (compat & FEATURE_COMPAT) != 0
        return img

    def close(self) -> None:
        if self._fh is not None:
            self._fh.close()
            self._fh = None

    def _ensure(self, blk: int) -> bytearray:
        if blk not in self.blocks:
            if self._fh is not None:
                self._fh.seek(blk * BLOCK_SIZE)
                data = self._fh.read(BLOCK_SIZE)
                if len(data) < BLOCK_SIZE:
                    data = data + b"\x00" * (BLOCK_SIZE - len(data))
                self.blocks[blk] = bytearray(data)
            else:
                self.blocks[blk] = bytearray(BLOCK_SIZE)
        return self.blocks[blk]

    def _write_super(self) -> None:
        sb = bytearray(1024)
        def u16(off: int, v: int) -> None:
            struct.pack_into("<H", sb, off, v & 0xFFFF)

        def u32(off: int, v: int) -> None:
            struct.pack_into("<I", sb, off, v & 0xFFFFFFFF)

        u32(0x00, self.ninodes)
        u32(0x04, self.nblocks)
        u32(0x0C, self.free_blocks)
        u32(0x10, self.free_inodes)
        u32(0x14, 0)  # first_data_block
        u32(0x18, 2)  # log_block_size -> 4096
        u32(0x1C, 2)  # log_cluster_size
        u32(0x20, self.blocks_per_group)
        u32(0x24, self.blocks_per_group)
        u32(0x28, self.inodes_per_group)
        u16(0x38, MAGIC)
        u16(0x3A, 1)  # VALID_FS
        u16(0x3C, 1)  # ERRORS_CONTINUE
        u32(0x4C, 1)  # DYNAMIC_REV
        u32(0x54, FIRST_INO)
        u16(0x58, INODE_SIZE)
        u32(0x5C, FEATURE_COMPAT if getattr(self, "has_journal", False) else 0)
        u32(0x60, FEATURE_INCOMPAT)
        u32(0x64, FEATURE_RO_COMPAT)
        u16(0xFE, DESC_SIZE)
        u32(0xE0, JOURNAL_INO if getattr(self, "has_journal", False) else 0)
        u16(0x15C, 32)  # min_extra_isize
        u16(0x15E, 32)  # want_extra_isize
        sb[0x78 : 0x78 + 6] = b"daveos"
        # Super lives at byte 1024 inside block 0.
        b0 = self._ensure(0)
        b0[SUPER_OFFSET : SUPER_OFFSET + 1024] = sb

    def _group_meta(self, g: int) -> tuple[int, int, int, int, int, int]:
        group_first = g * self.blocks_per_group
        group_count = min(self.blocks_per_group, self.nblocks - group_first)
        if g == 0:
            bmap = 1 + self.gdt_blocks
        else:
            bmap = group_first
        imap = bmap + 1
        itable = imap + 1
        first_data = itable + self.inode_table_blocks
        return group_first, group_count, bmap, imap, itable, first_data

    def _init_metadata(self) -> None:
        # Mark all bits used, then free usable data blocks.
        gdt = bytearray(self.gdt_blocks * BLOCK_SIZE)
        self.free_blocks = 0
        self.free_inodes = 0
        for g in range(self.num_groups):
            group_first, group_count, bmap, imap, itable, first_data = self._group_meta(g)
            bmap_buf = bytearray(b"\xff" * BLOCK_SIZE)
            gfree = 0
            for bit in range(group_count):
                absb = group_first + bit
                used = absb < first_data or absb >= self.nblocks
                if not used:
                    bmap_buf[bit // 8] &= ~(1 << (bit % 8))
                    gfree += 1
            self.blocks[bmap] = bmap_buf
            self.free_blocks += gfree

            imap_buf = bytearray(BLOCK_SIZE)
            gfree_i = self.inodes_per_group
            for bit in range(self.inodes_per_group):
                ino = g * self.inodes_per_group + bit + 1
                used = (g == 0 and ino < FIRST_INO) or ino > self.ninodes
                if used:
                    imap_buf[bit // 8] |= 1 << (bit % 8)
                    gfree_i -= 1
            self.blocks[imap] = imap_buf
            self.free_inodes += gfree_i

            for i in range(self.inode_table_blocks):
                self._ensure(itable + i)

            gd = bytearray(DESC_SIZE)
            struct.pack_into("<IIIHHH", gd, 0, bmap, imap, itable, gfree, gfree_i, 0)
            gdt[g * DESC_SIZE : g * DESC_SIZE + DESC_SIZE] = gd

        for i in range(self.gdt_blocks):
            self.blocks[1 + i] = gdt[i * BLOCK_SIZE : (i + 1) * BLOCK_SIZE]
        self._write_super()

    def _read_gd(self, g: int) -> bytearray:
        off = g * DESC_SIZE
        blk = 1 + off // BLOCK_SIZE
        bo = off % BLOCK_SIZE
        return self._ensure(blk)[bo : bo + DESC_SIZE]

    def _write_gd(self, g: int, gd: bytes) -> None:
        off = g * DESC_SIZE
        blk = 1 + off // BLOCK_SIZE
        bo = off % BLOCK_SIZE
        buf = self._ensure(blk)
        buf[bo : bo + DESC_SIZE] = gd

    def _inode_loc(self, ino: int) -> tuple[int, int]:
        g = (ino - 1) // self.inodes_per_group
        index = (ino - 1) % self.inodes_per_group
        gd = self._read_gd(g)
        itable = struct.unpack_from("<I", gd, 8)[0]
        byte_off = index * INODE_SIZE
        return itable + byte_off // BLOCK_SIZE, byte_off % BLOCK_SIZE

    def _read_inode(self, ino: int) -> bytearray:
        blk, off = self._inode_loc(ino)
        return bytearray(self._ensure(blk)[off : off + INODE_SIZE])

    def _write_inode(self, ino: int, raw: bytes) -> None:
        blk, off = self._inode_loc(ino)
        self._ensure(blk)[off : off + INODE_SIZE] = raw

    def _empty_inode(self, mode: int, nlink: int = 1, uid: int = 0, gid: int = 0) -> bytearray:
        raw = bytearray(INODE_SIZE)
        struct.pack_into("<HH", raw, 0, mode & 0xFFFF, uid & 0xFFFF)  # mode, uid
        struct.pack_into("<H", raw, 24, gid & 0xFFFF)  # gid
        # size_lo at 4 stays 0
        # Stamp host build time so ls -l is sensible before the guest
        # wall clock is seeded (daveos.epoch=… on bootargs).
        now = int(time.time()) & 0xFFFFFFFF
        struct.pack_into("<III", raw, 8, now, now, now)  # atime, ctime, mtime
        struct.pack_into("<H", raw, 26, nlink)  # links_count
        struct.pack_into("<I", raw, 32, EXTENTS_FL)  # flags
        # extent header in i_block
        struct.pack_into("<HHHHI", raw, 0x28, EXT_MAGIC, 0, 4, 0, 0)
        struct.pack_into("<H", raw, 0x80, 32)  # extra_isize
        struct.pack_into("<I", raw, 0x90, now)  # crtime
        return raw

    def _set_size(self, raw: bytearray, size: int) -> None:
        struct.pack_into("<I", raw, 4, size & 0xFFFFFFFF)
        struct.pack_into("<I", raw, 0x6C, (size >> 32) & 0xFFFFFFFF)

    def _add_blocks_lo(self, raw: bytearray, sectors: int) -> None:
        cur = struct.unpack_from("<I", raw, 28)[0]
        struct.pack_into("<I", raw, 28, cur + sectors)

    def _mark_block_used(self, blk: int) -> None:
        g = blk // self.blocks_per_group
        group_first, _gc, bmap, _imap, _it, _fd = self._group_meta(g)
        bit = blk - group_first
        bmap_buf = self._ensure(bmap)
        if bmap_buf[bit // 8] & (1 << (bit % 8)):
            raise RuntimeError(f"block {blk} already allocated")
        bmap_buf[bit // 8] |= 1 << (bit % 8)
        gd = bytearray(self._read_gd(g))
        free = struct.unpack_from("<H", gd, 12)[0] - 1
        struct.pack_into("<H", gd, 12, free)
        self._write_gd(g, gd)
        self.free_blocks -= 1
        self.alloc_hint = blk + 1
        self._ensure(blk)[:] = b"\x00" * BLOCK_SIZE

    def _find_contig(self, need: int, start_blk: int | None = None) -> int | None:
        """Return first free phys block of a contiguous run of |need|, or None."""
        if need <= 0:
            return None
        if start_blk is None:
            start_blk = self.alloc_hint or 0
        start_g = start_blk // self.blocks_per_group
        for gi in range(self.num_groups):
            g = (start_g + gi) % self.num_groups
            group_first, group_count, bmap, _imap, _it, first_data = self._group_meta(g)
            gd = self._read_gd(g)
            if struct.unpack_from("<H", gd, 12)[0] < need:
                continue
            bmap_buf = self._ensure(bmap)
            bit0 = 0
            if g == start_g and start_blk > group_first:
                bit0 = start_blk - group_first
            run = 0
            run_start = 0
            for bit in range(bit0, group_count):
                blk = group_first + bit
                if blk < first_data or (bmap_buf[bit // 8] & (1 << (bit % 8))):
                    run = 0
                    continue
                if run == 0:
                    run_start = blk
                run += 1
                if run >= need:
                    return run_start
            # Wrap within the start group: also scan bits before start_blk.
            if g == start_g and bit0 > 0:
                run = 0
                for bit in range(0, bit0):
                    blk = group_first + bit
                    if blk < first_data or (bmap_buf[bit // 8] & (1 << (bit % 8))):
                        run = 0
                        continue
                    if run == 0:
                        run_start = blk
                    run += 1
                    if run >= need:
                        return run_start
        return None

    def alloc_block(self) -> int:
        start = self._find_contig(1)
        if start is None:
            raise RuntimeError("out of blocks")
        self._mark_block_used(start)
        self._write_super()
        return start

    def alloc_blocks(self, n: int) -> list[int]:
        """Allocate |n| blocks, preferring contiguous runs (few extents)."""
        if n <= 0:
            return []
        if self.free_blocks < n:
            raise RuntimeError("out of blocks")
        out: list[int] = []
        remaining = n
        # Prefer one contiguous run for the whole file.
        start = self._find_contig(remaining)
        if start is not None:
            for i in range(remaining):
                self._mark_block_used(start + i)
                out.append(start + i)
            self._write_super()
            return out
        # Otherwise take the largest available contiguous chunks.
        while remaining > 0:
            # Binary-ish search for largest available run <= remaining.
            lo, hi = 1, remaining
            best = None
            while lo <= hi:
                mid = (lo + hi) // 2
                found = self._find_contig(mid)
                if found is not None:
                    best = (found, mid)
                    lo = mid + 1
                else:
                    hi = mid - 1
            if best is None:
                raise RuntimeError("out of blocks")
            start, take = best
            take = min(take, remaining)
            for i in range(take):
                self._mark_block_used(start + i)
                out.append(start + i)
            remaining -= take
        self._write_super()
        return out

    def free_block(self, blk: int) -> None:
        if blk <= 0 or blk >= self.nblocks:
            return
        g = blk // self.blocks_per_group
        group_first, _gc, bmap, _imap, _it, first_data = self._group_meta(g)
        if blk < first_data:
            return
        bit = blk - group_first
        bmap_buf = self._ensure(bmap)
        if not (bmap_buf[bit // 8] & (1 << (bit % 8))):
            return
        bmap_buf[bit // 8] &= ~(1 << (bit % 8))
        gd = bytearray(self._read_gd(g))
        free = struct.unpack_from("<H", gd, 12)[0] + 1
        struct.pack_into("<H", gd, 12, free)
        self._write_gd(g, gd)
        self.free_blocks += 1
        if blk in self.blocks:
            self.blocks[blk][:] = b"\x00" * BLOCK_SIZE

    def _extent_leaf_entries(
        self, leaf: bytes | bytearray
    ) -> list[tuple[int, int, int]]:
        """Parse depth-0 extent entries → (logical, length, phys)."""
        magic, entries, _max, depth, _gen = struct.unpack_from("<HHHHI", leaf, 0)
        if magic != EXT_MAGIC or depth != 0:
            return []
        out: list[tuple[int, int, int]] = []
        for e in range(entries):
            ee_block, ee_len, _hi, ee_lo = struct.unpack_from(
                "<IHHI", leaf, 12 + e * 12
            )
            out.append((ee_block, ee_len, ee_lo))
        return out

    def _inode_extents(self, raw: bytes | bytearray) -> list[tuple[int, int, int]]:
        """All leaf extents for an extents inode (depth 0 or 1)."""
        flags = struct.unpack_from("<I", raw, 32)[0]
        if (flags & EXTENTS_FL) == 0:
            return []
        magic, entries, _max, depth, _gen = struct.unpack_from("<HHHHI", raw, 0x28)
        if magic != EXT_MAGIC:
            return []
        if depth == 0:
            return self._extent_leaf_entries(raw[0x28 : 0x28 + 60])
        if depth != 1:
            raise RuntimeError(f"unsupported extent depth {depth}")
        out: list[tuple[int, int, int]] = []
        for e in range(entries):
            _ei_block, ei_leaf_lo, _ei_hi, _u = struct.unpack_from(
                "<IIHH", raw, 0x28 + 12 + e * 12
            )
            leaf = self._ensure(ei_leaf_lo)
            out.extend(self._extent_leaf_entries(leaf))
        return out

    def _phys_of_logical(self, raw: bytes | bytearray, lb: int) -> int | None:
        for ee_block, ee_len, ee_lo in self._inode_extents(raw):
            if ee_block <= lb < ee_block + ee_len:
                return ee_lo + (lb - ee_block)
        return None

    def _write_extent_runs(
        self, raw: bytearray, runs: list[tuple[int, int, int]]
    ) -> None:
        """Write (logical, length, phys) runs into inode (depth 0 or 1)."""
        # Split runs that exceed the initialized-extent max length.
        flat: list[tuple[int, int, int]] = []
        for logical, length, phys in runs:
            while length > 0:
                take = min(length, 32768)
                flat.append((logical, take, phys))
                logical += take
                phys += take
                length -= take
        # Free any previous depth-1 leaf blocks before rewriting.
        magic, entries, _max, depth, _gen = struct.unpack_from("<HHHHI", raw, 0x28)
        if magic == EXT_MAGIC and depth == 1:
            for e in range(entries):
                _ei_block, ei_leaf_lo, _ei_hi, _u = struct.unpack_from(
                    "<IIHH", raw, 0x28 + 12 + e * 12
                )
                self.free_block(ei_leaf_lo)
        if len(flat) <= 4:
            struct.pack_into("<HHHHI", raw, 0x28, EXT_MAGIC, len(flat), 4, 0, 0)
            for i, (logical, length, phys) in enumerate(flat):
                struct.pack_into(
                    "<IHHI", raw, 0x28 + 12 + i * 12, logical, length, 0, phys
                )
            for i in range(len(flat), 4):
                struct.pack_into("<IHHI", raw, 0x28 + 12 + i * 12, 0, 0, 0, 0)
            return
        # Depth-1: one leaf block holds all extents (max ~340).
        leaf_max = (BLOCK_SIZE - 12) // 12
        if len(flat) > leaf_max:
            raise RuntimeError(
                f"file needs {len(flat)} extents (max {leaf_max} in one leaf)"
            )
        leaf_blk = self.alloc_block()
        leaf = self._ensure(leaf_blk)
        leaf[:] = b"\x00" * BLOCK_SIZE
        struct.pack_into("<HHHHI", leaf, 0, EXT_MAGIC, len(flat), leaf_max, 0, 0)
        for i, (logical, length, phys) in enumerate(flat):
            struct.pack_into("<IHHI", leaf, 12 + i * 12, logical, length, 0, phys)
        # Root: single index covering logical 0.
        struct.pack_into("<HHHHI", raw, 0x28, EXT_MAGIC, 1, 4, 1, 0)
        struct.pack_into("<IIHH", raw, 0x28 + 12, 0, leaf_blk, 0, 0)
        for i in range(1, 4):
            struct.pack_into("<IIHH", raw, 0x28 + 12 + i * 12, 0, 0, 0, 0)

    def _free_inode_extents(self, raw: bytearray) -> None:
        flags = struct.unpack_from("<I", raw, 32)[0]
        if (flags & EXTENTS_FL) == 0:
            return
        magic, entries, _max, depth, _gen = struct.unpack_from("<HHHHI", raw, 0x28)
        if magic != EXT_MAGIC:
            return
        for _ee_block, ee_len, ee_lo in self._inode_extents(raw):
            for i in range(ee_len):
                self.free_block(ee_lo + i)
        if depth == 1:
            for e in range(entries):
                _ei_block, ei_leaf_lo, _ei_hi, _u = struct.unpack_from(
                    "<IIHH", raw, 0x28 + 12 + e * 12
                )
                self.free_block(ei_leaf_lo)

    def alloc_inode(self, is_dir: bool = False) -> int:
        for g in range(self.num_groups):
            gd = bytearray(self._read_gd(g))
            free_i = struct.unpack_from("<H", gd, 14)[0]
            if free_i == 0:
                continue
            _gf, _gc, _bmap, imap, _it, _fd = self._group_meta(g)
            imap_buf = self._ensure(imap)
            for bit in range(self.inodes_per_group):
                ino = g * self.inodes_per_group + bit + 1
                if g == 0 and ino < FIRST_INO:
                    continue
                if imap_buf[bit // 8] & (1 << (bit % 8)):
                    continue
                imap_buf[bit // 8] |= 1 << (bit % 8)
                free_i -= 1
                struct.pack_into("<H", gd, 14, free_i)
                if is_dir:
                    dirs = struct.unpack_from("<H", gd, 16)[0] + 1
                    struct.pack_into("<H", gd, 16, dirs)
                self._write_gd(g, gd)
                self.free_inodes -= 1
                self._write_super()
                return ino
        raise RuntimeError("out of inodes")

    def _extent_set(self, raw: bytearray, phys: int, logical: int = 0, length: int = 1) -> None:
        # Append or extend; promotes to a depth-1 leaf when >4 runs.
        runs = self._inode_extents(raw)
        if runs:
            ee_block, ee_len, ee_lo = runs[-1]
            if (
                ee_block + ee_len == logical
                and ee_lo + ee_len == phys
                and ee_len + length <= 32768
            ):
                runs[-1] = (ee_block, ee_len + length, ee_lo)
                self._write_extent_runs(raw, runs)
                return
        runs.append((logical, length, phys))
        self._write_extent_runs(raw, runs)

    def _dir_block_init(self, blk: int, self_ino: int, parent_ino: int) -> None:
        buf = self._ensure(blk)
        buf[:] = b"\x00" * BLOCK_SIZE
        # .
        struct.pack_into("<IHBB", buf, 0, self_ino, 12, 1, FT_DIR)
        buf[8] = ord(".")
        # ..
        struct.pack_into("<IHBB", buf, 12, parent_ino, BLOCK_SIZE - 12, 2, FT_DIR)
        buf[20] = ord(".")
        buf[21] = ord(".")

    def _create_root(self) -> None:
        raw = self._empty_inode(S_IFDIR | 0o755, nlink=2)
        dblk = self.alloc_block()
        self._extent_set(raw, dblk, 0, 1)
        self._add_blocks_lo(raw, BLOCK_SIZE // SECTOR)
        self._set_size(raw, BLOCK_SIZE)
        self._dir_block_init(dblk, ROOT_INO, ROOT_INO)
        self._write_inode(ROOT_INO, raw)
        gd = bytearray(self._read_gd(0))
        struct.pack_into("<H", gd, 16, 1)  # used_dirs
        self._write_gd(0, gd)

    def _create_journal(self) -> None:
        """Internal JBD2 journal on reserved inode 8."""
        want = self.nblocks // 64
        if want < 128:
            want = 128
        if want > 2048:
            want = 2048
        if want + 8 >= self.free_blocks:
            want = max(32, self.free_blocks // 4)
        blocks = self.alloc_blocks(want)
        raw = self._empty_inode(S_IFREG | 0o600, nlink=1)
        logical = 0
        i = 0
        while i < len(blocks):
            run = 1
            while (
                i + run < len(blocks)
                and blocks[i + run] == blocks[i] + run
                and run < 32768
            ):
                run += 1
            self._extent_set(raw, blocks[i], logical, run)
            logical += run
            i += run
        self._add_blocks_lo(raw, want * (BLOCK_SIZE // SECTOR))
        self._set_size(raw, want * BLOCK_SIZE)
        self._write_inode(JOURNAL_INO, raw)

        jsb = bytearray(BLOCK_SIZE)
        struct.pack_into(">I", jsb, 0, JBD2_MAGIC)
        struct.pack_into(">I", jsb, 4, 4)  # superblock v2
        struct.pack_into(">I", jsb, 8, 1)  # sequence
        struct.pack_into(">I", jsb, 0x0C, BLOCK_SIZE)
        struct.pack_into(">I", jsb, 0x10, want)  # maxlen
        struct.pack_into(">I", jsb, 0x14, 1)  # s_first
        struct.pack_into(">I", jsb, 0x18, 1)  # s_sequence
        struct.pack_into(">I", jsb, 0x1C, 0)  # s_start: clean
        self._ensure(blocks[0])[:] = jsb
        self.has_journal = True
        self._write_super()

    def _dir_lookup(self, dir_ino: int, name: str) -> int | None:
        raw = self._read_inode(dir_ino)
        size = struct.unpack_from("<I", raw, 4)[0]
        nblocks = (size + BLOCK_SIZE - 1) // BLOCK_SIZE
        name_b = name.encode()
        for lb in range(nblocks):
            phys = self._phys_of_logical(raw, lb)
            if phys is None:
                continue
            buf = self._ensure(phys)
            off = 0
            while off + 8 <= BLOCK_SIZE:
                ino, rec_len, name_len, _ft = struct.unpack_from("<IHBB", buf, off)
                if rec_len < 8:
                    break
                if ino and name_len == len(name_b) and buf[off + 8 : off + 8 + name_len] == name_b:
                    return ino
                off += rec_len
        return None

    def _dir_add(self, dir_ino: int, name: str, child_ino: int, ftype: int) -> None:
        if self._dir_lookup(dir_ino, name) is not None:
            raise FileExistsError(name)
        name_b = name.encode()
        need = dirent_rec_len(len(name_b))
        raw = self._read_inode(dir_ino)
        size = struct.unpack_from("<I", raw, 4)[0]
        nblocks = (size + BLOCK_SIZE - 1) // BLOCK_SIZE if size else 0

        def try_fit(phys: int) -> bool:
            buf = self._ensure(phys)
            off = 0
            while off + 8 <= BLOCK_SIZE:
                ino, rec_len, name_len, ft = struct.unpack_from("<IHBB", buf, off)
                if rec_len < 8:
                    return False
                used = 0 if ino == 0 else dirent_rec_len(name_len)
                spare = rec_len - used
                if spare >= need:
                    if ino != 0 and used:
                        struct.pack_into("<IHBB", buf, off, ino, used, name_len, ft)
                        off += used
                        # spare unchanged (= old rec_len - used)
                    struct.pack_into(
                        "<IHBB", buf, off, child_ino, spare, len(name_b), ftype
                    )
                    buf[off + 8 : off + 8 + len(name_b)] = name_b
                    return True
                if off + rec_len >= BLOCK_SIZE:
                    break
                off += rec_len
            return False

        for lb in range(nblocks):
            phys = self._phys_of_logical(raw, lb)
            if phys is None:
                phys = self.alloc_block()
                self._extent_set(raw, phys, lb, 1)
                self._add_blocks_lo(raw, BLOCK_SIZE // SECTOR)
                self._ensure(phys)[:] = b"\x00" * BLOCK_SIZE
                struct.pack_into("<IHBB", self._ensure(phys), 0, 0, BLOCK_SIZE, 0, 0)
            if try_fit(phys):
                self._write_inode(dir_ino, raw)
                return

        # New block
        lb = nblocks
        phys = self.alloc_block()
        self._extent_set(raw, phys, lb, 1)
        self._add_blocks_lo(raw, BLOCK_SIZE // SECTOR)
        buf = self._ensure(phys)
        buf[:] = b"\x00" * BLOCK_SIZE
        struct.pack_into("<IHBB", buf, 0, child_ino, BLOCK_SIZE, len(name_b), ftype)
        buf[8 : 8 + len(name_b)] = name_b
        self._set_size(raw, (lb + 1) * BLOCK_SIZE)
        self._write_inode(dir_ino, raw)

    def mkdir(self, parent: int, name: str, *, uid: int = 0, gid: int = 0) -> int:
        existing = self._dir_lookup(parent, name)
        if existing is not None:
            return existing
        ino = self.alloc_inode(is_dir=True)
        raw = self._empty_inode(S_IFDIR | 0o755, nlink=2, uid=uid, gid=gid)
        dblk = self.alloc_block()
        self._extent_set(raw, dblk, 0, 1)
        self._add_blocks_lo(raw, BLOCK_SIZE // SECTOR)
        self._set_size(raw, BLOCK_SIZE)
        self._dir_block_init(dblk, ino, parent)
        self._write_inode(ino, raw)
        self._dir_add(parent, name, ino, FT_DIR)
        # bump parent nlink
        praw = self._read_inode(parent)
        nlink = struct.unpack_from("<H", praw, 26)[0] + 1
        struct.pack_into("<H", praw, 26, nlink)
        self._write_inode(parent, praw)
        return ino

    def create_special(self, parent: int, name: str, mode: int, rdev: int) -> int:
        existing = self._dir_lookup(parent, name)
        if existing is not None:
            return existing
        ino = self.alloc_inode(False)
        raw = self._empty_inode(mode & 0xFFFF, nlink=1)
        # Device nodes store rdev in i_block[0]; clear the extent header.
        struct.pack_into("<I", raw, 0x28, rdev)
        struct.pack_into("<12s", raw, 0x2C, b"\0" * 12)
        self._write_inode(ino, raw)
        ftype = FT_CHR if (mode & 0o170000) == S_IFCHR else FT_BLK
        self._dir_add(parent, name, ino, ftype)
        return ino

    def write_file(
        self, parent: int, name: str, data: bytes, mode: int = 0o644, uid: int = 0, gid: int = 0
    ) -> int:
        existing = self._dir_lookup(parent, name)
        if existing is not None:
            ino = existing
            old = self._read_inode(ino)
            self._free_inode_extents(old)
            raw = self._empty_inode(S_IFREG | (mode & 0o7777), nlink=1, uid=uid, gid=gid)
        else:
            ino = self.alloc_inode(False)
            raw = self._empty_inode(S_IFREG | (mode & 0o7777), nlink=1, uid=uid, gid=gid)
            self._dir_add(parent, name, ino, FT_REG)
        if data:
            nblk = (len(data) + BLOCK_SIZE - 1) // BLOCK_SIZE
            phys_list = self.alloc_blocks(nblk)
            runs: list[tuple[int, int, int]] = []
            logical = 0
            while logical < nblk:
                run_first = phys_list[logical]
                run_len = 1
                while (
                    logical + run_len < nblk
                    and phys_list[logical + run_len] == run_first + run_len
                ):
                    run_len += 1
                runs.append((logical, run_len, run_first))
                self._add_blocks_lo(raw, run_len * (BLOCK_SIZE // SECTOR))
                for i in range(run_len):
                    chunk = data[(logical + i) * BLOCK_SIZE : (logical + i + 1) * BLOCK_SIZE]
                    buf = self._ensure(run_first + i)
                    buf[: len(chunk)] = chunk
                logical += run_len
            self._write_extent_runs(raw, runs)
        self._set_size(raw, len(data))
        self._write_inode(ino, raw)
        return ino

    def write_symlink(self, parent: int, name: str, target: str) -> int:
        """Fast symlink: the target lives in i_block, with no extents."""
        raw_target = target.encode()
        if not raw_target or len(raw_target) >= 60:
            raise ValueError(f"symlink target must be 1..59 bytes: {target!r}")
        existing = self._dir_lookup(parent, name)
        if existing is not None:
            ino = existing
            self._free_inode_extents(self._read_inode(ino))
        else:
            ino = self.alloc_inode(False)
            self._dir_add(parent, name, ino, FT_SYMLINK)
        raw = bytearray(INODE_SIZE)
        now = int(time.time()) & 0xFFFFFFFF
        struct.pack_into("<HH", raw, 0, S_IFLNK | 0o777, 0)
        struct.pack_into("<I", raw, 4, len(raw_target))
        struct.pack_into("<III", raw, 8, now, now, now)
        struct.pack_into("<H", raw, 26, 1)
        raw[0x28 : 0x28 + len(raw_target)] = raw_target
        struct.pack_into("<H", raw, 0x80, 32)  # extra_isize
        struct.pack_into("<I", raw, 0x90, now)  # crtime
        self._write_inode(ino, raw)
        return ino

    def read_symlink(self, ino: int) -> str:
        raw = self._read_inode(ino)
        size = struct.unpack_from("<I", raw, 4)[0]
        if size > 60:
            size = 60
        return bytes(raw[0x28 : 0x28 + size]).decode("utf-8", "replace")

    def _dir_entries(self, dir_ino: int) -> list[tuple[str, int, int]]:
        """Return (name, ino, file_type) for entries in |dir_ino|."""
        raw = self._read_inode(dir_ino)
        size = struct.unpack_from("<I", raw, 4)[0]
        nblocks = (size + BLOCK_SIZE - 1) // BLOCK_SIZE
        out: list[tuple[str, int, int]] = []
        for lb in range(nblocks):
            phys = self._phys_of_logical(raw, lb)
            if phys is None:
                continue
            buf = self._ensure(phys)
            off = 0
            while off + 8 <= BLOCK_SIZE:
                ino, rec_len, name_len, ft = struct.unpack_from("<IHBB", buf, off)
                if rec_len < 8:
                    break
                if ino and name_len:
                    name = buf[off + 8 : off + 8 + name_len].decode("utf-8", "replace")
                    if name not in (".", ".."):
                        out.append((name, ino, ft))
                if off + rec_len >= BLOCK_SIZE:
                    break
                off += rec_len
        return out

    def read_file(self, ino: int) -> tuple[bytes, int]:
        """Return (data, mode_with_type) for a regular file inode."""
        raw = self._read_inode(ino)
        mode = struct.unpack_from("<H", raw, 0)[0]
        size = struct.unpack_from("<I", raw, 4)[0]
        size |= struct.unpack_from("<I", raw, 0x6C)[0] << 32
        if size == 0:
            return b"", mode
        data = bytearray(size)
        nblocks = (size + BLOCK_SIZE - 1) // BLOCK_SIZE
        for lb in range(nblocks):
            phys = self._phys_of_logical(raw, lb)
            if phys is None:
                continue
            chunk = self._ensure(phys)
            lo = lb * BLOCK_SIZE
            hi = min(lo + BLOCK_SIZE, size)
            data[lo:hi] = chunk[: hi - lo]
        return bytes(data), mode

    def walk(self, dir_ino: int = ROOT_INO, prefix: str = ""):
        """Yield (path, ino, file_type) depth-first under |dir_ino|."""
        for name, ino, ft in self._dir_entries(dir_ino):
            path = f"{prefix}/{name}" if prefix else name
            yield path, ino, ft
            if ft == FT_DIR:
                yield from self.walk(ino, path)

    def merge_driver_accounts(self, donor: "Ext4Image") -> None:
        """Update reserved rows only on persistent disks using default keeps."""
        src = donor._dir_lookup(ROOT_INO, "etc")
        dst = self._dir_lookup(ROOT_INO, "etc")
        if not src or not dst:
            return
        for db in ("passwd", "group", "shadow"):
            new = donor._dir_lookup(src, db)
            old = self._dir_lookup(dst, db)
            if not new or not old:
                continue
            raw = self._read_inode(old)
            mode, uid = struct.unpack_from("<HH", raw)
            gid, = struct.unpack_from("<H", raw, 24)
            if mode & 0o170000 != S_IFREG:
                raise ValueError(f"etc/{db} is not a regular file")
            data, _ = self.read_file(old)
            updated = add_driver_accounts(f"etc/{db}", data, donor.read_file(new)[0])
            if updated != data:
                self.write_file(dst, db, updated, mode, uid, gid)

    def merge_from(
        self, donor: "Ext4Image", keep_prefixes: tuple[str, ...] = ("home",)
    ) -> int:
        """Copy every path from |donor| except those under |keep_prefixes|."""

        def kept(path: str) -> bool:
            for p in keep_prefixes:
                if path == p or path.startswith(p + "/"):
                    return True
            return False

        n = 0
        for path, ino, ft in donor.walk():
            if kept(path):
                continue
            if ft == FT_DIR:
                parent = ROOT_INO
                parts = path.split("/")
                for d in parts:
                    parent = self.mkdir(parent, d)
                n += 1
            elif ft == FT_REG:
                data, mode = donor.read_file(ino)
                install_path(self, path, data, mode & 0o7777)
                n += 1
            elif ft in (FT_CHR, FT_BLK):
                parts = path.split("/")
                parent = ROOT_INO
                for d in parts[:-1]:
                    parent = self.mkdir(parent, d)
                raw = donor._read_inode(ino)
                mode = struct.unpack_from("<H", raw, 0)[0]
                rdev = struct.unpack_from("<I", raw, 0x28)[0]
                self.create_special(parent, parts[-1], mode, rdev)
                n += 1
            elif ft == FT_SYMLINK:
                parts = path.split("/")
                parent = ROOT_INO
                for d in parts[:-1]:
                    parent = self.mkdir(parent, d)
                self.write_symlink(parent, parts[-1], donor.read_symlink(ino))
                n += 1
        return n

    def finish(self, path: str) -> int:
        self._write_super()
        size = self.nsectors * SECTOR
        # Close the backing fd before rewriting the same path.
        backing = self._path
        self.close()
        if backing is not None and os.path.abspath(path) == os.path.abspath(backing):
            with open(path, "r+b") as f:
                f.truncate(size)
                for blk, data in sorted(self.blocks.items()):
                    f.seek(blk * BLOCK_SIZE)
                    f.write(data)
            return size
        with open(path, "wb") as f:
            f.truncate(size)
            for blk, data in sorted(self.blocks.items()):
                f.seek(blk * BLOCK_SIZE)
                f.write(data)
        return size


# uid/gid of the account that owns each home directory. Files installed
# under that home (e.g. home/dallison/.profile) are owned by the account so
# the user can edit them. Root's home stays root-owned.
HOME_OWNERS = {"dallison": (1000, 1000)}


def home_owner(dest: str) -> tuple[int, int]:
    parts = [p for p in dest.strip("/").split("/") if p]
    if len(parts) >= 3 and parts[0] == "home" and parts[1] in HOME_OWNERS:
        return HOME_OWNERS[parts[1]]
    return (0, 0)


def install_symlink(img: Ext4Image, link: str, target: str) -> None:
    link = link.strip("/")
    parts = [p for p in link.split("/") if p]
    if not parts:
        raise ValueError("empty symlink path")
    parent = ROOT_INO
    for d in parts[:-1]:
        nxt = img._dir_lookup(parent, d)
        if nxt is None:
            nxt = img.mkdir(parent, d)
        parent = nxt
    img.write_symlink(parent, parts[-1], target)


def install_path(img: Ext4Image, dest: str, data: bytes, mode: int = 0o644) -> None:
    dest = dest.strip("/")
    parts = [p for p in dest.split("/") if p]
    if not parts:
        raise ValueError("empty dest")
    parent = ROOT_INO
    for d in parts[:-1]:
        nxt = img._dir_lookup(parent, d)
        if nxt is None:
            nxt = img.mkdir(parent, d)
        parent = nxt
    uid, gid = home_owner(dest)
    img.write_file(parent, parts[-1], data, mode, uid=uid, gid=gid)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("-o", "--output", required=True)
    ap.add_argument(
        "--blocks",
        type=int,
        default=2097152,
        help="512-byte sectors (default 1GiB)",
    )
    ap.add_argument("--size-mb", type=int, default=0, help="alternate size in MiB")
    ap.add_argument("--ninodes", type=int, default=0)
    ap.add_argument("--bin", action="append", default=[], metavar="NAME=PATH")
    ap.add_argument("--file", action="append", default=[], metavar="DEST=PATH")
    ap.add_argument(
        "--symlink",
        action="append",
        default=[],
        metavar="LINK=TARGET",
        help="fast symlink; TARGET is the stored path (relative is fine)",
    )
    ap.add_argument("--tree", action="append", default=[], metavar="DEST=DIR")
    ap.add_argument("--with-ramdisk-dev", action="store_true")
    ap.add_argument(
        "--merge-from",
        metavar="IMAGE",
        help="Update -o in place from IMAGE, preserving --keep prefixes",
    )
    ap.add_argument(
        "--keep",
        action="append",
        default=[],
        metavar="PREFIX",
        help=(
            "Path prefix/file to preserve during --merge-from "
            "(default: home + etc/{passwd,group,shadow,sudoers,shells})"
        ),
    )
    args = ap.parse_args()

    if args.merge_from:
        if not os.path.isfile(args.merge_from):
            print(f"--merge-from not found: {args.merge_from}", file=sys.stderr)
            return 2
        keep = tuple(args.keep) if args.keep else DEFAULT_KEEP
        if not os.path.isfile(args.output):
            # First run: seed the persistent image from the pristine build.
            import shutil

            shutil.copyfile(args.merge_from, args.output)
            print(
                f"seeded {args.output} from {args.merge_from} "
                f"(will keep {', '.join(keep)} on later merges)"
            )
            return 0
        try:
            dest = Ext4Image.open(args.output)
            donor = Ext4Image.open(args.merge_from)
        except ValueError as e:
            print(f"merge open failed: {e}", file=sys.stderr)
            return 2
        try:
            if not args.keep:
                dest.merge_driver_accounts(donor)
            n = dest.merge_from(donor, keep)
            size = dest.finish(args.output)
        except ValueError as e:
            print(f"merge failed: {e}", file=sys.stderr)
            return 2
        finally:
            donor.close()
            dest.close()
        print(
            f"merged {n} paths from {args.merge_from} into {args.output} "
            f"(kept {', '.join(keep)}; logical {size} bytes)"
        )
        return 0

    nsectors = args.blocks
    if args.size_mb:
        nsectors = args.size_mb * 1024 * 1024 // SECTOR

    img = Ext4Image(nsectors, args.ninodes)
    img.mkdir(ROOT_INO, "dev")
    img.mkdir(ROOT_INO, "bin")
    img.mkdir(ROOT_INO, "lib")
    img.mkdir(ROOT_INO, "tmp")
    img.mkdir(ROOT_INO, "ramdisk")
    img.mkdir(ROOT_INO, "root")
    home_ino = img.mkdir(ROOT_INO, "home")
    for name, (uid, gid) in HOME_OWNERS.items():
        img.mkdir(home_ino, name, uid=uid, gid=gid)
    img.mkdir(ROOT_INO, "etc")
    img.mkdir(ROOT_INO, "usr")
    etc_ino = img._dir_lookup(ROOT_INO, "etc")
    assert etc_ino is not None
    img.mkdir(etc_ino, "init.d")
    initd_ino = img._dir_lookup(etc_ino, "init.d")
    assert initd_ino is not None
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
            print(f"bad --file {item!r}", file=sys.stderr)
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
            print(f"bad --tree {item!r}", file=sys.stderr)
            return 2
        dest, root = item.split("=", 1)
        if not os.path.isdir(root):
            print(f"--tree source not a directory: {root}", file=sys.stderr)
            return 2
        dest = dest.strip("/")
        for dirpath, _dirnames, filenames in os.walk(root):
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
    img.create_special(dev, "null", S_IFCHR | 0o666, RDEV_NULL)
    if args.with_ramdisk_dev:
        img.create_special(dev, "ramdisk", S_IFBLK | 0o666, RDEV_RAMDISK)

    bin_ino = img._dir_lookup(ROOT_INO, "bin")
    lib_ino = img._dir_lookup(ROOT_INO, "lib")
    assert bin_ino is not None and lib_ino is not None
    for item in args.bin:
        if "=" not in item:
            print(f"bad --bin {item!r}", file=sys.stderr)
            return 2
        name, path = item.split("=", 1)
        with open(path, "rb") as f:
            data = f.read()
        parent = bin_ino
        base = name
        if "/" in name:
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
            if base.endswith(".so"):
                parent = lib_ino
            else:
                mods = img._dir_lookup(lib_ino, "modules")
                if mods is None:
                    mods = img.mkdir(lib_ino, "modules")
                parent = mods
        mode = 0o4755 if base in ("sudo", "su", "passwd") else 0o755
        img.write_file(parent, base, data, mode)

    for item in args.symlink:
        if "=" not in item:
            print(f"bad --symlink {item!r}", file=sys.stderr)
            return 2
        link, target = item.split("=", 1)
        if not link or not target:
            print(f"bad --symlink {item!r}", file=sys.stderr)
            return 2
        install_symlink(img, link, target)

    img.write_file(ROOT_INO, "msg", b"vfs hello\n", 0o644)
    size = img.finish(args.output)
    print(
        f"wrote {args.output} (logical {size} bytes, "
        f"{img.num_groups} groups, {len(args.bin)} bins, ext4)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
