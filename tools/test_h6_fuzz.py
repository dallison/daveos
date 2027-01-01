#!/usr/bin/env python3
"""H6 regression test: mount malformed/fuzzed ext4 and SquashFS images on kernel drivers."""

from pathlib import Path
import random
import struct
import tempfile

from mkext4 import Ext4Image, ROOT_INO, install_path
import mksquashfs
from test_exec_startup import boot, shell_image

GUEST = b"""\
exec >/dev/console 2>&1
mkdir -p /mnt
for img in /fuzz/ext4_*.img; do
    if /sbin/mount -t ext4 "$img" /mnt 2>/dev/null; then
        ls /mnt >/dev/null 2>&1 || true
        cat /mnt/f >/dev/null 2>&1 || true
        /sbin/umount /mnt 2>/dev/null || true
    fi
done
echo H6-EXT4: ok
for img in /fuzz/sqfs_*.img; do
    if /sbin/mount -t squashfs "$img" /mnt 2>/dev/null; then
        ls /mnt >/dev/null 2>&1 || true
        cat /mnt/f0 >/dev/null 2>&1 || true
        /sbin/umount /mnt 2>/dev/null || true
    fi
done
echo H6-SQUASHFS: ok
echo H6-FUZZ-DONE
"""


def make_base_ext4(tmp: Path) -> bytes:
    p = tmp / "base.ext4"
    fs = Ext4Image(4 * 2048)  # 4 MiB in 512-byte sectors
    try:
        install_path(fs, "f", b"hello-h6\n" * 64, 0o644)
        fs.finish(str(p))
    finally:
        fs.close()
    return p.read_bytes()


def make_base_squashfs(tmp: Path) -> bytes:
    src = tmp / "sqsrc"
    src.mkdir()
    # Create enough files with 4 KiB block size so metadata exceeds 4 KiB
    # (exercises the 8 KiB packed_ buffer fix).
    for i in range(180):
        (src / f"f{i}").write_bytes(f"payload-{i:04d}-".encode() * 8)
    root = mksquashfs.Node("", mksquashfs.S_IFDIR | 0o755)
    mksquashfs.add_tree(root, str(src))
    return mksquashfs.build_image(root)


def mutate(data: bytes, rng: random.Random, flips: int) -> bytes:
    buf = bytearray(data)
    n = len(buf)
    for _ in range(flips):
        idx = rng.randrange(n)
        buf[idx] ^= 1 << rng.randrange(8)
    return bytes(buf)


def build_fuzz_ext4(base: bytes) -> dict[str, bytes]:
    out: dict[str, bytes] = {}
    sb = 1024

    # 1. Oversized s_desc_size (offset 0xFE in superblock)
    b = bytearray(base)
    struct.pack_into("<H", b, sb + 0xFE, 512)
    out["ext4_bad_desc_size.img"] = bytes(b)

    # 2. Unchecked s_blocks_per_group / s_inodes_per_group (> 8 * block_size)
    b = bytearray(base)
    struct.pack_into("<I", b, sb + 0x20, 0x7FFFFFFF)
    struct.pack_into("<I", b, sb + 0x28, 0x7FFFFFFF)
    out["ext4_bad_group_counts.img"] = bytes(b)

    # 3. Corrupted extent header eh_entries > eh_max in root inode (ino 2)
    # Find inode table block from group 0 descriptor at block 1 (offset 4096).
    b = bytearray(base)
    itable_blk = struct.unpack_from("<I", b, 4096 + 8)[0]
    root_ino_off = itable_blk * 4096 + (ROOT_INO - 1) * 256
    # i_block starts at offset 40 in inode; eh_entries is at +2.
    struct.pack_into("<H", b, root_ino_off + 40 + 2, 100)
    out["ext4_bad_extents.img"] = bytes(b)

    # 4. Journal inode with 64-bit size > 32-bit (ino 8)
    b = bytearray(base)
    j_ino_off = itable_blk * 4096 + (8 - 1) * 256
    struct.pack_into("<I", b, j_ino_off + 108, 0x00000010)  # i_size_high
    out["ext4_bad_journal_len.img"] = bytes(b)

    # 5. Deterministic random bit-flip fuzzing
    rng = random.Random(0x5AFE7E4)
    for i in range(2):
        out[f"ext4_fuzz_{i}.img"] = mutate(base, rng, flips=32)

    return out


def build_fuzz_squashfs(base: bytes) -> dict[str, bytes]:
    out: dict[str, bytes] = {}
    # 0. Valid 4 KiB-block image with >4 KiB metadata (must mount and read cleanly)
    out["sqfs_valid_large_meta.img"] = base

    # 1. Oversized block_size / block_log
    b = bytearray(base)
    struct.pack_into("<I", b, 12, 1 << 24)
    struct.pack_into("<H", b, 22, 24)
    out["sqfs_bad_blocksize.img"] = bytes(b)

    # 2. Corrupted inode_table_start / directory_table_start past EOF
    b = bytearray(base)
    struct.pack_into("<Q", b, 64, 0xFFFFFFFF00000000)
    struct.pack_into("<Q", b, 72, 0xFFFFFFFF00000000)
    out["sqfs_bad_tables.img"] = bytes(b)

    # 3. Deterministic random bit-flip fuzzing
    rng = random.Random(0x5AFE50F5)
    for i in range(2):
        out[f"sqfs_fuzz_{i}.img"] = mutate(base, rng, flips=24)

    return out


def main() -> int:
    with tempfile.TemporaryDirectory() as tmp_s:
        tmp = Path(tmp_s)
        base_ext4 = make_base_ext4(tmp)
        base_sqfs = make_base_squashfs(tmp)
        fuzz_imgs = {}
        fuzz_imgs.update(build_fuzz_ext4(base_ext4))
        fuzz_imgs.update(build_fuzz_squashfs(base_sqfs))

        root = tmp / "root.img"
        dtb = tmp / "bootargs.dtb"
        fs = shell_image(root, "/h6-fuzz.sh")
        try:
            install_path(fs, "h6-fuzz.sh", GUEST, 0o755)
            for name, data in fuzz_imgs.items():
                install_path(fs, f"fuzz/{name}", data, 0o644)
            fs.finish(str(root))
        finally:
            fs.close()

        # Boot with daveos.ext4d_root=0 so kernel ext4 and kernel squashfs
        # drivers handle the mounts directly.
        log = boot(
            root,
            dtb,
            cache_mb=16,
            stop=b"H6-FUZZ-DONE",
            smmu_stage=None,
            ram_mb=1024,
            extra_bootargs="daveos.ext4d_root=0",
        )
        print(log)
        assert "H6-EXT4: ok" in log, "missing H6-EXT4: ok"
        assert "H6-SQUASHFS: ok" in log, "missing H6-SQUASHFS: ok"
        assert "PANIC" not in log and "halting" not in log, "kernel panicked"
        assert "contract_assert" not in log, "kernel contract_assert failed"
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
