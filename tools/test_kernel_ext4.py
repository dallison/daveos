"""Check kernel_ext4 in a microkernel build: root and USB volumes, no ext4d.

Uses disposable QEMU disks, never host devices. Build //:kernel and
//:rootfs_img with kernel_services and kernel_ext4 enabled first.
"""

from pathlib import Path
import runpy
import tempfile

from mkext4 import Ext4Image, ROOT_INO, install_path
from test_exec_startup import boot, shell_image
from test_ext4_recovery import recovery_image


START = b"exec >/dev/console 2>&1\nexec /bin/bash /check.sh\n"

ROOT_CHECK = b"""\
set -e
trap 'echo "line $LINENO FAIL-KERNEL-EXT4"' ERR
grep -q ' / ext4 ' /proc/mounts
if grep -q svcext4 /proc/filesystems /proc/mounts; then false; fi
if pidof ext4d || pidof virtioblkd; then false; fi
test ! -e /sbin/ext4d
if test -f /root-ack; then
    test "$(cat /root-ack)" = acknowledged
    test "$(wc -c < /root-data)" -eq 65539
    echo SECOND-PASS-KERNEL-EXT4
else
    /bin/demo/service_demo ext4 /root-data
    echo acknowledged > /root-ack
    sync
    echo FIRST-PASS-KERNEL-EXT4
fi
"""

USB_CHECK = b"""\
set -e
trap 'echo "line $LINENO FAIL-KERNEL-EXT4"' ERR
echo 'USB test login: '
mkdir -p /mnt /mnt2
until /bin/flight status | grep -q '^usb .*online .*online'; do sleep 0.05; done
wait_disk() {
    for i in {1..150}; do
        if (exec 9</dev/sda) 2>/dev/null; then return 0; fi
        sleep 0.02
    done
    return 1
}
wait_disk
if test -f /expect-blank; then
    # An unrecognised removable disk must be refused, never formatted.
    if /sbin/mount -t ext4 /dev/sda /mnt 2>/dev/null; then false; fi
    wait_disk
    echo PASS-KERNEL-EXT4
    exit
fi
exec 7<>/dev/sda
if /sbin/mount -t ext4 /dev/sda /mnt 2>/dev/null; then false; fi
exec 7>&-
/sbin/mount -t ext4 /dev/sda /mnt
test "$(cat /mnt/marker)" = new
if (exec 7</dev/sda) 2>/dev/null; then false; fi
if /sbin/mount -t ext4 /dev/sda /mnt2 2>/dev/null; then false; fi
echo acknowledged > /mnt/last
/sbin/umount /mnt
wait_disk
for d in usbstoraged usbd xhcid; do
    /sbin/mount -t ext4 /dev/sda /mnt
    test "$(cat /mnt/last)" = acknowledged
    old=$(pidof "$d")
    kill -9 "$old"
    # The mount holds the old disk, so a raw open needs the replacement.
    wait_disk
    if (echo lost > /mnt/stale && sync /mnt/stale) 2>/dev/null; then false; fi
    /sbin/umount /mnt
    /sbin/mount -t ext4 /dev/sda /mnt
    test "$(cat /mnt/last)" = acknowledged
    /sbin/umount /mnt
    wait_disk
    echo "restarted $d"
done
echo PASS-KERNEL-EXT4
"""


def make_root(root: Path, check: bytes, extra: dict[str, bytes] = {}) -> None:
    image = shell_image(root, "/start.sh")
    try:
        install_path(image, "start.sh", START, 0o755)
        install_path(image, "check.sh", check, 0o755)
        for name, data in extra.items():
            install_path(image, name, data)
        image.finish(str(root))
    finally:
        image.close()


def check_root(tmp: Path) -> None:
    root = tmp / "root.img"
    make_root(root, ROOT_CHECK)
    for marker in ("FIRST-PASS-KERNEL-EXT4", "SECOND-PASS-KERNEL-EXT4"):
        log = boot(root, tmp / "bootargs.dtb", 64, stop=b"-KERNEL-EXT4")
        print(log)
        if marker not in log or "rootfs: ext4 cache=" not in log or "FAIL-" in log:
            raise SystemExit("kernel ext4 root failed")


def check_usb(tmp: Path, blank: bool) -> None:
    root, usb = tmp / "root.img", tmp / "usb.img"
    make_root(root, USB_CHECK, {"expect-blank": b""} if blank else {})
    if blank:
        before = bytes(4 * 1024 * 1024)
        usb.write_bytes(before)
    else:
        recovery_image(usb, "committed")
    # Three USB driver restarts take longer than the default boot limit.
    log = boot(root, tmp / "bootargs.dtb", 64, stop=b"-KERNEL-EXT4",
               extra_after=b"USB test login", extra_seconds=10,
               extra_qemu_args=(
                   "-device", "qemu-xhci,id=xhci",
                   "-drive", f"if=none,file={usb},format=raw,id=usb0",
                   "-device", "usb-storage,bus=xhci.0,drive=usb0,removable=true"))
    print(log)
    if "PASS-KERNEL-EXT4" not in log or "FAIL-" in log:
        raise SystemExit("kernel ext4 on USB failed")
    if blank:
        if usb.read_bytes() != before:
            raise SystemExit("blank USB disk was modified")
        return
    fs = Ext4Image.open(str(usb))
    try:
        assert fs.read_file(fs._dir_lookup(ROOT_INO, "marker"))[0] == b"new\n"
        assert fs.read_file(fs._dir_lookup(ROOT_INO, "last"))[0] == b"acknowledged\n"
    finally:
        fs.close()


def main() -> None:
    cfg = runpy.run_path("daveos_config.bzl")["cfg"]
    if not (cfg("kernel_services") and cfg("kernel_ext4")):
        raise SystemExit("needs kernel_services and kernel_ext4 on")
    with tempfile.TemporaryDirectory() as tmp:
        check_root(Path(tmp))
        if cfg("kernel_usb_xhci"):
            check_usb(Path(tmp), blank=False)
            check_usb(Path(tmp), blank=True)
    print("kernel ext4: PASS")


if __name__ == "__main__":
    main()
