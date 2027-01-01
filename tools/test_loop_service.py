"""Exercise Flight's loop driver on disposable RAM and ext4 files in QEMU."""

from pathlib import Path
import runpy
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, shell_image
from test_ext4_recovery import recovery_image

START = b"""\
exec >/dev/console 2>&1
exec /bin/bash /loop-check.sh
"""

CHECK = b"""\
set -e
trap 'echo "line $LINENO FAIL-LOOP-SERVICE"' ERR
until /bin/flight status | grep -q '^loop .*online .*online'; do sleep 0.05; done
driver=$(pidof loopd)
fds() { ls /proc/$driver/fd | wc -l; }
before=$(fds)
# The second boot uses kernel ext4 on the disk written by the first, which
# goes through ext4d unless the build sets kernel_ext4.
if test -e /disk-alias; then
    test "$(md5sum < /disk-alias)" = "$(md5sum < /written)"
    echo DISK-LOOP-PERSISTED
else
    cp /original /disk-image
    ln /disk-image /disk-alias
fi
/bin/demo/service_demo loop-image /disk-image /disk-alias
test "$(fds)" -eq "$before"
/sbin/losetup /dev/loop2 /disk-image
test "$(fds)" -eq "$((before + 1))"
if /sbin/losetup /dev/loop3 /disk-alias 2>/dev/null; then false; fi
dd if=/write-pattern of=/dev/loop2 bs=66048 count=1
test "$(md5sum < /disk-alias)" = "$(md5sum < /written)"
test "$(md5sum < /dev/loop2)" = "$(md5sum < /written-padded)"
/sbin/losetup -d /dev/loop2
test "$(fds)" -eq "$before"
echo DISK-LOOP-OK
cp /original /tmp/image
exec 7<>/tmp/image
/sbin/losetup /dev/loop0 /tmp/image
test "$(fds)" -eq "$((before + 1))"
if /sbin/losetup /dev/loop1 /tmp/image 2>/dev/null; then false; fi
if (echo change >&7) 2>/dev/null; then false; fi
exec 7>&-
# Only a kernel ext4 root permits built-in ext4 mounts. Exercise automatic
# attachment while slot zero is occupied, including failure cleanup.
mkdir -p /mnt
if grep -q ' / ext4 ' /proc/mounts; then
    cp /original /tmp/bad
    if /sbin/mount -t ext4 /tmp/bad /mnt 2>/dev/null; then false; fi
    test "$(fds)" -eq "$((before + 1))"
    cp /secondary.img /tmp/auto
    /sbin/mount -t ext4 /tmp/auto /mnt
    test "$(fds)" -eq "$((before + 2))"
    if /sbin/losetup -d /dev/loop1 2>/dev/null; then false; fi
    test "$(cat /mnt/marker)" = new
    /sbin/umount /mnt
    test "$(fds)" -eq "$((before + 1))"
    # An explicit loop must also stay pinned across a built-in mount.
    /sbin/losetup /dev/loop1 /secondary.img
    /sbin/mount -t ext4 /dev/loop1 /mnt
    if /sbin/losetup -d /dev/loop1 2>/dev/null; then false; fi
    test "$(cat /mnt/marker)" = new
    /sbin/umount /mnt
    /sbin/losetup -d /dev/loop1
    echo AUTO-LOOP-OK
else
    # ext4d cannot consume a loop, even if it contains a valid filesystem.
    /sbin/losetup /dev/loop1 /secondary.img
    if /sbin/mount -t svcext4 /dev/loop1 /mnt 2>/dev/null; then false; fi
    /sbin/losetup -d /dev/loop1
    # A detached secondary ext4d volume stays alive through the image grant.
    cp /secondary.img /tmp/volume
    /sbin/mount -t svcext4 /tmp/volume /mnt
    cp /original /mnt/image
    /sbin/losetup /dev/loop1 /mnt/image
    /sbin/umount /mnt
    if (: > /tmp/volume) 2>/dev/null; then false; fi
    test "$(md5sum < /dev/loop1)" = "$(md5sum < /padded)"
    /sbin/losetup -d /dev/loop1
    # Read a real nested squashfsd -> loopd -> root ext4d image.
    mkdir /tmp/src
    cp /original /tmp/src/payload
    /bin/mksquashfs /tmp/src /tmp/test.sqfs
    cp /tmp/test.sqfs /disk.sqfs
    /sbin/drvd fs /sbin/squashfsd &
    supervisor=$!
    sleep 0.2
    /sbin/losetup /dev/loop1 /disk.sqfs
    /sbin/mount -t svcfs /dev/loop1 /mnt
    if /sbin/losetup -d /dev/loop1 2>/dev/null; then false; fi
    test "$(md5sum < /mnt/payload)" = "$(md5sum < /original)"
    /sbin/umount /mnt
    # Drain the asynchronous release with a subsequent mount.
    /sbin/mount -t svcfs /tmp/test.sqfs /mnt
    /sbin/losetup -d /dev/loop1
    /sbin/umount /mnt
    kill -TERM "$supervisor"
    wait "$supervisor"
    echo NESTED-LOOP-OK
fi
test "$(fds)" -eq "$((before + 1))"
# One full RPC plus a partial sector. Reads pad and writes never extend.
dd if=/dev/loop0 of=/tmp/copy bs=66048 count=1
test "$(md5sum < /tmp/copy)" = "$(md5sum < /padded)"
dd if=/write-pattern of=/dev/loop0 bs=66048 count=1
/sbin/losetup -d /dev/loop0
test "$(fds)" -eq "$before"
test "$(md5sum < /tmp/image)" = "$(md5sum < /written)"
/sbin/losetup /dev/loop0 /tmp/image
exec 8</dev/loop0
/sbin/losetup /dev/loop2 /disk-alias
exec 9</dev/loop2
kill -9 "$driver"
until new=$(pidof loopd) && test -n "$new" && test "$new" != "$driver"; do
    sleep 0.05
done
if cat /dev/loop0 >/dev/null 2>&1; then false; fi
if (: > /tmp/image) 2>/dev/null; then false; fi
if cat /dev/loop2 >/dev/null 2>&1; then false; fi
if (: > /disk-image) 2>/dev/null; then false; fi
/sbin/losetup -d /dev/loop2
/sbin/losetup /dev/loop2 /disk-image
if cat <&9 >/dev/null 2>&1; then false; fi
exec 9<&-
test "$(md5sum < /dev/loop2)" = "$(md5sum < /written-padded)"
/sbin/losetup -d /dev/loop2
/sbin/losetup -d /dev/loop0
/sbin/losetup /dev/loop0 /tmp/image
if cat <&8 >/dev/null 2>&1; then false; fi
exec 8<&-
test "$(md5sum < /dev/loop0)" = "$(md5sum < /written-padded)"
/sbin/losetup -d /dev/loop0
echo PASS-LOOP-SERVICE
"""


def run() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        fs = shell_image(root, "/loop-test.sh")
        try:
            install_path(fs, "loop-test.sh", START, 0o755)
            install_path(fs, "loop-check.sh", CHECK, 0o755)
            secondary = recovery_image(Path(tmp) / "secondary.img", "committed")
            install_path(fs, "secondary.img", secondary)
            original = bytes(range(256)) * 256 + b"partial sector"
            pattern = bytes(reversed(range(256))) * 258
            written = pattern[:len(original)]
            install_path(fs, "original", original)
            install_path(fs, "padded", original.ljust(len(pattern), b"\0"))
            install_path(fs, "write-pattern", pattern)
            install_path(fs, "written", written)
            install_path(fs, "written-padded", written.ljust(len(pattern), b"\0"))
            fs.finish(str(root))
        finally:
            fs.close()
        builtin = runpy.run_path("daveos_config.bzl")["cfg"]("kernel_ext4")
        for args in ("", "daveos.ext4d_root=0"):
            kernel_root = builtin or bool(args)
            log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"-LOOP-SERVICE",
                       extra_bootargs=args)
            print(log)
            if ("PASS-LOOP-SERVICE" not in log or "DISK-LOOP-OK" not in log or
                    ("AUTO-LOOP-OK" if kernel_root else "NESTED-LOOP-OK") not in log or
                    (args and "DISK-LOOP-PERSISTED" not in log)):
                raise SystemExit("loop service failed")


if __name__ == "__main__":
    run()
