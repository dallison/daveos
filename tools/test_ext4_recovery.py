"""Phase E3 reference: recover disposable ext4 volumes with the kernel driver.

Run from the repository root after building //:kernel and //:rootfs_img with
kernel_loop enabled. The same volumes can later be given to the ext4 service.
"""

from pathlib import Path
import struct
import tempfile

from mkext4 import Ext4Image, JBD2_MAGIC, JOURNAL_INO, ROOT_INO, SECTOR, install_path
from test_exec_startup import boot, shell_image


def recovery_image(path: Path, committed: bool) -> bytes:
    """Stop a one-block transaction just before or after its commit record."""
    fs = Ext4Image(4 * 1024 * 1024 // SECTOR)
    marker = fs.write_file(ROOT_INO, "marker", b"old\n")

    def physical(ino: int, logical: int) -> int:
        block = fs._phys_of_logical(fs._read_inode(ino), logical)
        if block is None:
            raise ValueError(f"missing block {logical} of fixture inode {ino}")
        return block

    def journal(logical: int) -> bytearray:
        return fs._ensure(physical(JOURNAL_INO, logical))

    # DaveOS journals data as well as metadata. Keep the size unchanged so
    # only the marker's data block needs to be in this transaction.
    home = physical(marker, 0)
    sequence = 1
    struct.pack_into(">II", journal(0), 0x18, sequence, 1)  # s_sequence, s_start
    # Descriptor and one tag: SAME_UUID | LAST_TAG (ext4_journal.cc).
    struct.pack_into(">IIIIHH", journal(1), 0, JBD2_MAGIC, 1, sequence, home, 0, 2 | 8)
    journal(2)[:4] = b"new\n"
    if committed:
        struct.pack_into(">III", journal(3), 0, JBD2_MAGIC, 2, sequence)
    fs.finish(str(path))
    return path.read_bytes()


SCRIPT = b"""\
set -e
trap 'echo FAIL-EXT4-RECOVERY' ERR
mkdir -p /mnt
for state in committed incomplete; do
    echo "checking $state"
    expected=old
    if test "$state" = committed; then expected=new; fi
    cp "/$state.img" /tmp/volume.img
    /sbin/mount -t ext4 /tmp/volume.img /mnt
    /sbin/losetup -a | grep -q '/dev/loop0: /tmp/volume.img'
    if /sbin/losetup -d /dev/loop0 2>/dev/null; then false; fi
    test "$(cat /mnt/marker)" = "$expected"
    /sbin/umount /mnt
    test -z "$(/sbin/losetup -a)"

    # A clean remount must see the checkpointed home block without replay.
    /sbin/mount -t ext4 /tmp/volume.img /mnt
    test "$(cat /mnt/marker)" = "$expected"
    echo "$state" > /mnt/created
    /sbin/umount /mnt
    /sbin/mount -t ext4 /tmp/volume.img /mnt
    test "$(cat /mnt/created)" = "$state"
    test "$(cat /mnt/marker)" = "$expected"
    /sbin/umount /mnt
    rm /tmp/volume.img
done
echo PASS-EXT4-RECOVERY
"""


def main() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        image = shell_image(root, "/recovery.sh")
        try:
            for state in ("committed", "incomplete"):
                volume = recovery_image(Path(tmp) / f"{state}.img", state == "committed")
                install_path(image, f"{state}.img", volume)
            install_path(image, "recovery.sh",
                         b"exec >/dev/console 2>&1\nexec /bin/bash /check.sh\n", 0o755)
            install_path(image, "check.sh", SCRIPT, 0o755)
            image.finish(str(root))
        finally:
            image.close()
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"-EXT4-RECOVERY")
    print(log)
    if "PASS-EXT4-RECOVERY" not in log:
        raise SystemExit("secondary ext4 recovery failed")
    for state in ("committed", "incomplete"):
        case = log.partition(f"checking {state}")[2].partition("checking ")[0]
        if case.count("ext4: journal replay complete") != 1:
            raise SystemExit(f"{state}: expected one replay and none on remount")


if __name__ == "__main__":
    main()
