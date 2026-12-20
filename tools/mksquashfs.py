#!/usr/bin/env python3
"""Build a SquashFS 4.0 image for DaveOS.

The image is little-endian, compressor id 1 (gzip/zlib). Metadata and
data blocks are zlib-compressed unless compression does not shrink them.
Fragments are disabled; a short tail is stored as its own data block.
"""

from __future__ import annotations

import argparse
import os
import stat
import struct
import sys
import time
import zlib

MAGIC = 0x73717368
BLOCK_SIZE = 131072
BLOCK_LOG = 17
META = 8192
COMP_GZIP = 1

INODE_DIR = 1
INODE_FILE = 2
INODE_SYMLINK = 3

S_IFMT = 0o170000
S_IFDIR = 0o040000
S_IFREG = 0o100000
S_IFLNK = 0o120000


def le16(n: int) -> bytes:
    return struct.pack("<H", n & 0xFFFF)


def le32(n: int) -> bytes:
    return struct.pack("<I", n & 0xFFFFFFFF)


def le64(n: int) -> bytes:
    return struct.pack("<Q", n & 0xFFFFFFFFFFFFFFFF)


def compress_block(data: bytes) -> tuple[bytes, bool]:
    packed = zlib.compress(data, 9)
    if len(packed) < len(data):
        return packed, False
    return data, True


FORCE_UNCOMPRESSED = False


def compress_block_maybe(data: bytes) -> tuple[bytes, bool]:
    if FORCE_UNCOMPRESSED:
        return data, True
    return compress_block(data)


class MetaWriter:
    def __init__(self) -> None:
        self.blocks: list[bytes] = []
        self.buf = bytearray()
        self.offsets: list[int] = []

    def tell(self) -> tuple[int, int]:
        return len(self.blocks), len(self.buf)

    def write(self, data: bytes) -> tuple[int, int]:
        start = self.tell()
        view = memoryview(data)
        while view:
            room = META - len(self.buf)
            take = min(room, len(view))
            self.buf.extend(view[:take])
            view = view[take:]
            if len(self.buf) == META:
                self.blocks.append(bytes(self.buf))
                self.buf.clear()
        return start

    def finish(self) -> bytes:
        if self.buf:
            self.blocks.append(bytes(self.buf))
            self.buf.clear()
        out = bytearray()
        self.offsets = []
        for block in self.blocks:
            self.offsets.append(len(out))
            packed, raw = compress_block_maybe(block)
            header = len(packed) | (0x8000 if raw else 0)
            out.extend(le16(header))
            out.extend(packed)
        return bytes(out)

    def disk_ref(self, block: int, offset: int) -> int:
        return (self.offsets[block] << 16) | offset


class Node:
    def __init__(self, name: str, mode: int) -> None:
        self.name = name
        self.mode = mode
        self.ino = 0
        self.mtime = int(time.time())
        self.children: list[Node] = []
        self.data = b""
        self.target = ""
        self.parent: Node | None = None
        self.start_block = 0
        self.block_sizes: list[int] = []
        self.ino_block = 0
        self.ino_off = 0
        self.dir_block = 0
        self.dir_off = 0
        self.dir_size = 0


def add_tree(root: Node, src: str) -> None:
    for dirpath, dirnames, filenames in os.walk(src):
        rel = os.path.relpath(dirpath, src)
        parent = root
        if rel != ".":
            for part in rel.split(os.sep):
                parent = next(c for c in parent.children if c.name == part)
        dirnames.sort()
        filenames.sort()
        for name in dirnames:
            path = os.path.join(dirpath, name)
            st = os.lstat(path)
            node = Node(name, S_IFDIR | (st.st_mode & 0o7777))
            node.parent = parent
            parent.children.append(node)
        for name in filenames:
            path = os.path.join(dirpath, name)
            st = os.lstat(path)
            if stat.S_ISLNK(st.st_mode):
                node = Node(name, S_IFLNK | 0o777)
                node.target = os.readlink(path)
            elif stat.S_ISREG(st.st_mode):
                node = Node(name, S_IFREG | (st.st_mode & 0o7777))
                with open(path, "rb") as f:
                    node.data = f.read()
            else:
                continue
            node.parent = parent
            parent.children.append(node)


def assign_inos(node: Node, next_ino: list[int]) -> None:
    node.ino = next_ino[0]
    next_ino[0] += 1
    for child in node.children:
        assign_inos(child, next_ino)


def inode_header(node: Node, itype: int) -> bytes:
    return (
        le16(itype)
        + le16(node.mode & 0xFFFF)
        + le16(0)
        + le16(0)
        + le32(node.mtime)
        + le32(node.ino)
    )


def inode_bytes(node: Node, dir_disk_off: int) -> bytes:
    kind = node.mode & S_IFMT
    if kind == S_IFDIR:
        return (
            inode_header(node, INODE_DIR)
            + le32(dir_disk_off)
            + le32(2 + len(node.children))
            + le16(node.dir_size + 3)
            + le16(node.dir_off)
            + le32(node.parent.ino if node.parent else 0)
        )
    if kind == S_IFREG:
        body = (
            inode_header(node, INODE_FILE)
            + le32(node.start_block)
            + le32(0xFFFFFFFF)
            + le32(0)
            + le32(len(node.data))
        )
        for sz in node.block_sizes:
            body += le32(sz)
        return body
    target = node.target.encode()
    return inode_header(node, INODE_SYMLINK) + le32(1) + le32(len(target)) + target


def dir_listing(node: Node, inode_offsets: list[int] | None) -> bytes:
    listing = bytearray()
    i = 0
    children = node.children
    while i < len(children):
        first = i
        last = i + 1
        while last < len(children) and last - first < 256:
            delta = children[last].ino - children[first].ino
            if delta < -32768 or delta > 32767:
                break
            # Each entry stores only an offset in the header's inode block.
            if (inode_offsets is not None and
                    children[last].ino_block != children[first].ino_block):
                break
            last += 1
        listing.extend(le32(last - first - 1))
        start = 0 if inode_offsets is None else inode_offsets[children[first].ino_block]
        listing.extend(le32(start))
        listing.extend(le32(children[first].ino))
        for child in children[first:last]:
            listing.extend(le16(child.ino_off))
            listing.extend(struct.pack("<h", child.ino - children[first].ino))
            itype = {S_IFDIR: INODE_DIR, S_IFREG: INODE_FILE, S_IFLNK: INODE_SYMLINK}[
                child.mode & S_IFMT
            ]
            listing.extend(le16(itype))
            name = child.name.encode()
            listing.extend(le16(len(name) - 1))
            listing.extend(name)
        i = last
    return bytes(listing)


def write_inodes(root: Node, dir_offsets: list[int] | None) -> MetaWriter:
    inodes = MetaWriter()

    def emit(node: Node) -> None:
        disk = 0
        if dir_offsets is not None and (node.mode & S_IFMT) == S_IFDIR:
            disk = dir_offsets[node.dir_block] if dir_offsets else 0
        node.ino_block, node.ino_off = inodes.write(inode_bytes(node, disk))
        for child in node.children:
            emit(child)

    emit(root)
    inodes.finish()
    return inodes


def write_dirs(root: Node, inode_offsets: list[int] | None) -> MetaWriter:
    dirs = MetaWriter()

    def emit(node: Node) -> None:
        listing = dir_listing(node, inode_offsets)
        node.dir_block, node.dir_off = dirs.write(listing)
        node.dir_size = len(listing)
        for child in node.children:
            if (child.mode & S_IFMT) == S_IFDIR:
                emit(child)

    emit(root)
    dirs.finish()
    return dirs


def build_image(root: Node) -> bytes:
    assign_inos(root, [1])
    data = bytearray()
    data_start = 96

    def emit_file(node: Node) -> None:
        if (node.mode & S_IFMT) == S_IFREG:
            node.start_block = data_start + len(data)
            node.block_sizes = []
            off = 0
            while off < len(node.data):
                chunk = node.data[off : off + BLOCK_SIZE]
                packed, raw = compress_block_maybe(chunk)
                node.block_sizes.append(len(packed) | (0x01000000 if raw else 0))
                data.extend(packed)
                off += BLOCK_SIZE
        for child in node.children:
            emit_file(child)

    emit_file(root)

    # Inode sizes do not depend on the directory disk offsets, so one
    # extra pass is enough to publish the final metadata references.
    write_dirs(root, None)
    inodes = write_inodes(root, None)
    dirs = write_dirs(root, inodes.offsets)
    inodes = write_inodes(root, dirs.offsets)
    dirs = write_dirs(root, inodes.offsets)
    inode_bytes_out = inodes.finish()
    dir_bytes = dirs.finish()

    inode_table_start = data_start + len(data)
    directory_table_start = inode_table_start + len(inode_bytes_out)
    id_table_start = directory_table_start + len(dir_bytes)

    ids = MetaWriter()
    ids.write(le32(0) + le32(0))
    id_bytes = ids.finish()
    id_index_at = id_table_start + len(id_bytes)

    ninodes = 0

    def count(node: Node) -> None:
        nonlocal ninodes
        ninodes += 1
        for child in node.children:
            count(child)

    count(root)

    bytes_used = id_index_at + 8
    root_ref = inodes.disk_ref(root.ino_block, root.ino_off)

    sb = bytearray(96)
    struct.pack_into("<I", sb, 0, MAGIC)
    struct.pack_into("<I", sb, 4, ninodes)
    struct.pack_into("<I", sb, 8, int(time.time()))
    struct.pack_into("<I", sb, 12, BLOCK_SIZE)
    struct.pack_into("<I", sb, 16, 0)
    struct.pack_into("<H", sb, 20, COMP_GZIP)
    struct.pack_into("<H", sb, 22, BLOCK_LOG)
    struct.pack_into("<H", sb, 24, 0x0010)  # no fragments
    struct.pack_into("<H", sb, 26, 2)
    struct.pack_into("<H", sb, 28, 4)
    struct.pack_into("<H", sb, 30, 0)
    struct.pack_into("<Q", sb, 32, root_ref)
    struct.pack_into("<Q", sb, 40, bytes_used)
    struct.pack_into("<Q", sb, 48, id_index_at)
    struct.pack_into("<Q", sb, 56, 0xFFFFFFFFFFFFFFFF)
    struct.pack_into("<Q", sb, 64, inode_table_start)
    struct.pack_into("<Q", sb, 72, directory_table_start)
    struct.pack_into("<Q", sb, 80, 0xFFFFFFFFFFFFFFFF)
    struct.pack_into("<Q", sb, 88, 0xFFFFFFFFFFFFFFFF)

    image = bytearray(sb)
    image.extend(data)
    image.extend(inode_bytes_out)
    image.extend(dir_bytes)
    image.extend(id_bytes)
    image.extend(le64(id_table_start))
    if len(image) % 4096:
        image.extend(b"\0" * (4096 - (len(image) % 4096)))
    return bytes(image)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("source", help="directory to pack")
    ap.add_argument("image", help="output squashfs image")
    ap.add_argument("--uncompressed", action="store_true")
    args = ap.parse_args()
    global FORCE_UNCOMPRESSED
    FORCE_UNCOMPRESSED = args.uncompressed
    root = Node("", S_IFDIR | 0o755)
    add_tree(root, args.source)
    image = build_image(root)
    with open(args.image, "wb") as f:
        f.write(image)
    print(f"wrote {args.image} ({len(image)} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
