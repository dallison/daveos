"""Boot the real init and Flight from an ext4d-owned disposable virtio disk."""

from pathlib import Path
import re
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, require_ext4d, shell_image
from test_ext4_recovery import recovery_image


GUEST = b"""\
exec >/dev/console 2>&1
exec /bin/bash /root-check.sh
"""

CHECK = b"""\
set -e
trap 'echo "line $LINENO FAIL-EXT4-ROOT"' ERR
cat /proc/mounts
if grep -q ' / ext4 ' /proc/mounts; then
    test "$(cat /root-ack)" = acknowledged
    test "$(wc -c < /root-data)" -eq 65539
    test "$(wc -c < /root-shared)" -eq 4102
    echo RECOVERY-PASS-EXT4-ROOT
    exit
fi
grep -q '^/dev/vda / svcext4 ' /proc/mounts
ps -p 2,3 -o user,comm > /run/storage-owners
grep -q '^drv-blk  *virtioblkd$' /run/storage-owners
grep -q '^drv-ext4  *ext4d$' /run/storage-owners
for pid in 2 3; do
    grep -q '^Groups:\t$' /proc/$pid/status
    grep -q '^NoNewPrivs:\t1$' /proc/$pid/status
done
grep -q 'devpts /dev/pts tmpfs ' /proc/mounts
grep -q 'tmpfs /dev/shm tmpfs ' /proc/mounts
if (exec 7</dev/vda) 2>/dev/null; then false; fi
if test -f /root-ack; then
    test "$(cat /root-ack)" = acknowledged
    test "$(wc -c < /root-data)" -eq 65539
    test "$(wc -c < /root-shared)" -eq 4102
    /bin/demo/service_demo ext4-check /
    test "$(cat /proc/2/comm)" = virtioblkd
    test "$(cat /proc/3/comm)" = ext4d
    driver=3
    mkdir /root-mnt
    cp /secondary.img /tmp/volume.img
    if /sbin/mount -t svcext4 /secondary.img /root-mnt 2>/dev/null; then false; fi
    /sbin/mount -t svcext4 /tmp/volume.img /root-mnt
    test "$(cat /root-mnt/marker)" = new
    echo secondary > /root-mnt/created
    /sbin/umount /root-mnt
    rmdir /root-mnt
    exec 7<>/root-data
    /bin/demo/service_demo ext4-root-loss 7 &
    until test -f /run/loss-ready; do sleep 0.05; done
    kill -KILL "$driver"
    wait
else
    /bin/demo/service_demo ext4-pager
    /bin/demo/service_demo ext4-shared
    DAVEOS_EXEC_PROFILE=1 DAVEOS_EXEC_PAGING=1 /bin/flight status
    DAVEOS_EXEC_PROFILE=1 DAVEOS_EXEC_PAGING=0 /bin/flight status
    /bin/demo/service_demo ext4 /root-data
    /bin/demo/service_demo ext4-ops /
    echo acknowledged > /root-ack
    echo FIRST-PASS-EXT4-ROOT
fi
"""


def run() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        dtb = Path(tmp) / "bootargs.dtb"
        fs = shell_image(root, "/root-test.sh")
        try:
            secondary = recovery_image(Path(tmp) / "secondary.img", "committed")
            install_path(fs, "secondary.img", secondary)
            install_path(fs, "root-test.sh", GUEST, 0o755)
            install_path(fs, "root-check.sh", CHECK, 0o755)
            fs.finish(str(root))
        finally:
            fs.close()
        args = ""
        loss_notice = "init: ext4d exited; root unavailable"
        for marker in ("FIRST-PASS-EXT4-ROOT", "PASS-EXT4-ROOT-LOSS"):
            # PID 1 and the client can report driver loss in either order.
            log = boot(root, dtb, 64, stop=marker.encode(), extra_bootargs=args,
                       also_wait_for=loss_notice.encode() if marker.endswith("-LOSS") else b"",
                       extra_after=b"init: adastra ready", extra_seconds=8)
            print(log)
            if (marker not in log or "init: adastra ready" not in log
                    or "root mounted by ext4d" not in log or "rootfs: ext4 cache=" in log
                    or "virtio-blk: mmio ok" in log or "virtioblkd: slot " not in log
                    or "mount -a failed" in log or "FAIL-EXT4-ROOT" in log):
                raise SystemExit("userspace ext4 root boot failed")
            if marker.startswith("FIRST"):
                deferred = re.findall(r"exec: flight .*?deferred=(\d+)", log)
                if len(deferred) != 2 or not int(deferred[0]) or int(deferred[1]):
                    raise SystemExit("missing paged or eager Flight execution")
                if not re.search(r"ld: (ctors|reloc) fills=[1-9]", log):
                    raise SystemExit("no service-backed executable page fills")
            else:
                if loss_notice not in log:
                    raise SystemExit("PID 1 missed loss of its resident driver")
                if log.count("ext4: journal replay complete") != 1:
                    raise SystemExit("missing secondary recovery under service root")
        # A separate, explicitly selected recovery boot can read the same
        # disk after driver loss. No live remount or fallback is permitted.
        log = boot(root, dtb, 64, stop=b"RECOVERY-PASS-EXT4-ROOT",
                   extra_bootargs="daveos.ext4d_root=0")
        print(log)
        if "RECOVERY-PASS-EXT4-ROOT" not in log or "rootfs: ext4 cache=" not in log:
            raise SystemExit("kernel recovery boot failed")
        bad = Path(tmp) / "invalid.img"
        before = recovery_image(bad, "invalid")
        log = boot(bad, dtb, 64, stop=b"rootfs: service boot stopped", extra_bootargs=args)
        print(log)
        if ("root mount failed" not in log or "service boot stopped" not in log
                or "rootfs: ext4 cache=" in log or bad.read_bytes() != before):
            raise SystemExit("damaged root not rejected intact")


if __name__ == "__main__":
    require_ext4d()
    run()
