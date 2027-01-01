"""Recover disposable ext4 volumes with the kernel or --service driver.

Run from the repository root after building //:kernel and //:rootfs_img with
kernel_loop enabled. --service also needs kernel_services and checks that the
kernel driver can read the resulting image after an ext4d restart. For
--barriers or --torn, also build //user/services:ext4_barrier_test. It runs the EL0
filesystem directly against a simulated write cache, without a mount grant.
"""

import argparse
from pathlib import Path
import struct
import tempfile

from mkext4 import BLOCK_SIZE, Ext4Image, JBD2_MAGIC, JOURNAL_INO, ROOT_INO, SECTOR, install_path
from test_exec_startup import boot, require_ext4d, shell_image


def recovery_image(path: Path, state: str) -> bytes:
    """A one-block transaction at a crash boundary, or a damaged journal."""
    fs = Ext4Image(4 * 1024 * 1024 // SECTOR)
    if state == "full":
        fs.write_file(ROOT_INO, "empty", b"")
        fs.write_file(ROOT_INO, "filler", bytes((fs.free_blocks - 3) * BLOCK_SIZE))
        assert fs.free_blocks == 3
        fs.finish(str(path))
        return path.read_bytes()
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
    home = physical(JOURNAL_INO if state == "invalid" else marker, 0)
    sequence = 1
    struct.pack_into(">II", journal(0), 0x18, sequence, 1)  # s_sequence, s_start
    # Descriptor and one tag: SAME_UUID | LAST_TAG (ext4_journal.cc).
    struct.pack_into(">IIIIHH", journal(1), 0, JBD2_MAGIC, 1, sequence, home, 0, 2 | 8)
    journal(2)[:4] = b"new\n"
    if state == "stale":
        # An old commit at the right location is not this descriptor's commit.
        struct.pack_into(">III", journal(3), 0, JBD2_MAGIC, 2, sequence + 1)
    elif state != "incomplete":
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


SERVICE_SCRIPT = b"""\
set -e
trap 'echo "line $LINENO FAIL-EXT4-RECOVERY"' ERR
mkdir -p /mnt /mnt2
/sbin/drvd --transport="$transport" ext4 /sbin/ext4d &
supervisor=$!
sleep 0.2
driver=$(pidof ext4d)
before=$(ls /proc/$driver/fd | wc -l)
wait_release() {
    for i in {1..20}; do
        test "$(ls /proc/$driver/fd | wc -l)" -eq "$before" && return 0
        sleep 0.02
    done
    return 1
}
# A valid root-backed image, the root disk and an explicit loop must be refused.
if /sbin/mount -t svcext4 /committed.img /mnt 2>/dev/null; then false; fi
if /sbin/mount -t svcext4 /dev/vda /mnt 2>/dev/null; then false; fi
cp /committed.img /tmp/volume.img
/sbin/losetup /dev/loop0 /tmp/volume.img
if /sbin/mount -t svcext4 /dev/loop0 /mnt 2>/dev/null; then false; fi
if /sbin/mount -t svcext4 /tmp/volume.img /mnt 2>/dev/null; then false; fi
/sbin/losetup -d /dev/loop0
# A committed tag pointing back into the journal must fail without writing.
cp /invalid.img /tmp/bad.img
for i in 1 2 3; do
    if /sbin/mount -t svcext4 /tmp/bad.img /mnt 2>/dev/null; then false; fi
done
test "$(md5sum < /tmp/bad.img)" = "$(md5sum < /invalid.img)"
test "$(ls /proc/$driver/fd | wc -l)" -eq "$before"
echo "checking full"
cp /full.img /tmp/volume.img
/sbin/mount -t svcext4 /tmp/volume.img /mnt
/bin/demo/service_demo ext4-full /mnt/empty
# No orphaned allocations and no dirty journal. A smaller request still fits.
test "$(md5sum < /tmp/volume.img)" = "$(md5sum < /full.img)"
echo retry > /mnt/empty
test "$(cat /mnt/empty)" = retry
/sbin/umount /mnt
wait_release
echo "checking stale"
cp /stale.img /tmp/volume.img
/sbin/mount -t svcext4 /tmp/volume.img /mnt
test "$(cat /mnt/marker)" = old
/sbin/umount /mnt
wait_release
for state in committed incomplete; do
    echo "checking $state"
    expected=old
    if test "$state" = committed; then expected=new; fi
    cp "/$state.img" /tmp/volume.img
    exec 7<>/tmp/volume.img
    /sbin/mount -t svcext4 /tmp/volume.img /mnt
    test -z "$(/sbin/losetup -a)"
    if /sbin/mount -t svcext4 /tmp/volume.img /mnt2 2>/dev/null; then false; fi
    if /sbin/losetup /dev/loop0 /tmp/volume.img 2>/dev/null; then false; fi
    if /sbin/mount -t ext4 /tmp/volume.img /mnt2 2>/dev/null; then false; fi
    if (: > /tmp/volume.img) 2>/dev/null; then false; fi
    if (echo change >&7) 2>/dev/null; then false; fi
    exec 7>&-
    test "$(cat /mnt/marker)" = "$expected"
    mkdir /mnt/sub
    echo "longer than state" > /mnt/sub/created
    echo "$state" > /mnt/sub/created
    chmod 600 /mnt/sub/created
    ls /mnt/sub | grep -q created
    /bin/demo/service_demo ext4 /mnt/sub/data
    /bin/demo/service_demo ext4-ops /mnt
    exec 8</mnt/sub/created
    /sbin/umount /mnt
    if /sbin/mount -t svcext4 /tmp/volume.img /mnt 2>/dev/null; then false; fi
    test "$(cat <&8)" = "$state"
    exec 8<&-
    # Release travels asynchronously. Wait for the source descriptor to close.
    wait_release
    /sbin/mount -t svcext4 /tmp/volume.img /mnt
    test "$(cat /mnt/marker)" = "$expected"
    test "$(cat /mnt/sub/created)" = "$state"
    /bin/demo/service_demo ext4-check /mnt
    echo acknowledged > /mnt/last
    /sbin/losetup /dev/loop0 /mnt/last
    test "$(dd if=/dev/loop0 bs=12 count=1 status=none)" = acknowledged
    kill -9 "$driver"
    sleep 0.3
    driver=$(pidof ext4d)
    if cat /mnt/last 2>/dev/null; then false; fi
    # The replacement ext4d must not receive I/O from the old image. The
    # live loop driver reports the failed final fsync but frees the slot.
    if cat /dev/loop0 >/dev/null 2>&1; then false; fi
    if /sbin/losetup -d /dev/loop0 2>/dev/null; then false; fi
    test -z "$(/sbin/losetup -a)"
    /sbin/umount /mnt
    /sbin/mount -t svcext4 /tmp/volume.img /mnt
    test "$(cat /mnt/last)" = acknowledged
    test ! -e /mnt/right
    /sbin/umount /mnt
    wait_release
    /sbin/mount -t ext4 /tmp/volume.img /mnt
    test "$(cat /mnt/marker)" = "$expected"
    test "$(cat /mnt/last)" = acknowledged
    test "$(cat /mnt/sub/created)" = "$state"
    test "$(wc -c < /mnt/sub/data)" -eq 65539
    /sbin/umount /mnt
    rm /tmp/volume.img
done
kill -TERM "$supervisor"
wait "$supervisor"
echo PASS-EXT4-RECOVERY
"""


def main() -> None:
    parser = argparse.ArgumentParser()
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--service", action="store_true")
    mode.add_argument("--barriers", action="store_true")
    mode.add_argument("--torn", action="store_true")
    args = parser.parse_args()
    if args.barriers or args.torn:
        return check_barriers(args.torn)
    if args.service:
        require_ext4d()
    for transport in (("subspace", "pipe") if args.service else ("kernel",)):
        print("ext4 recovery:", transport)
        check(transport)


def check_barriers(torn: bool) -> None:
    label = "TORN" if torn else "BARRIERS"
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        volume = Path(tmp) / "barrier.img"
        fs = Ext4Image(4 * 1024 * 1024 // SECTOR)
        fs.write_file(ROOT_INO, "marker", b"old\n")
        fs.mkdir(fs.mkdir(ROOT_INO, "left"), "source")
        fs.mkdir(fs.mkdir(ROOT_INO, "right"), "victim")
        fs.finish(str(volume))
        image = shell_image(root, "/barrier.sh")
        try:
            install_path(image, "barrier.img", volume.read_bytes())
            binary = Path("bazel-bin/user/services/ext4_barrier_test")
            install_path(image, "barrier-test", binary.read_bytes(), 0o755)
            install_path(image, "barrier.sh", f"""\
exec >/dev/console 2>&1
/barrier-test {"--torn" if torn else ""} || echo FAIL-EXT4-{label}
""".encode(), 0o755)
            image.finish(str(root))
        finally:
            image.close()
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=f"-EXT4-{label}".encode())
    print(log)
    if f"PASS-EXT4-{label}" not in log:
        raise SystemExit("ext4 journal barrier test failed")


def check(transport: str) -> None:
    cases = ("committed", "incomplete")
    if transport != "kernel":
        cases += ("stale", "invalid", "full")
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        image = shell_image(root, "/recovery.sh")
        try:
            for state in cases:
                volume = recovery_image(Path(tmp) / f"{state}.img", state)
                install_path(image, f"{state}.img", volume)
            install_path(image, "recovery.sh",
                         b"exec >/dev/console 2>&1\nexec /bin/bash /check.sh\n", 0o755)
            script = SCRIPT
            if transport != "kernel":
                script = f"transport={transport}\n".encode() + SERVICE_SCRIPT
            install_path(image, "check.sh", script, 0o755)
            image.finish(str(root))
        finally:
            image.close()
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"-EXT4-RECOVERY",
                   extra_bootargs="daveos.ext4d_root=0")
    print(log)
    if "PASS-EXT4-RECOVERY" not in log:
        raise SystemExit("secondary ext4 recovery failed")
    for state in cases:
        if state in ("invalid", "full"):
            continue
        case = log.partition(f"checking {state}")[2].partition("checking ")[0]
        if case.count("ext4: journal replay complete") != 1:
            raise SystemExit(f"{state}: expected one replay and none on remount")


if __name__ == "__main__":
    main()
