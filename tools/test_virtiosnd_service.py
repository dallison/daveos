#!/usr/bin/env python3
"""Verify userspace virtiosndd (/dev/pcm0) playback and drvd restart in QEMU."""

import tempfile
from pathlib import Path

from mkext4 import install_path
from test_exec_startup import boot, shell_image

GUEST = b"""\
exec >/dev/console 2>&1
exec /bin/bash /snd-check.sh
"""

CHECK = b"""\
set -e
trap 'echo "line $LINENO FAIL-VIRTIOSND"' ERR
/sbin/drvd virtio-snd /sbin/virtiosndd &
until test -c /dev/pcm0; do sleep 0.05; done
dd if=/bin/adastra of=/dev/pcm0 bs=3840 count=2
pid=$(pidof virtiosndd)
kill -9 "$pid"
until newpid=$(pidof virtiosndd) && test -n "$newpid" && test "$newpid" != "$pid"; do
    sleep 0.05
done
dd if=/bin/adastra of=/dev/pcm0 bs=3840 count=2
echo PASS-VIRTIOSND
"""


def run() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        dtb = Path(tmp) / "bootargs.dtb"
        fs = shell_image(root, "/snd-test.sh")
        try:
            install_path(fs, "snd-test.sh", GUEST, 0o755)
            install_path(fs, "snd-check.sh", CHECK, 0o755)
            fs.finish(str(root))
        finally:
            fs.close()
        log = boot(
            root,
            dtb,
            64,
            stop=b"PASS-VIRTIOSND",
            extra_qemu_args=("-audiodev", "none,id=snd0",
                             "-device", "virtio-sound-device,audiodev=snd0"),
            extra_after=b"init: adastra ready",
            extra_seconds=8,
        )
        print(log)
        if ("PASS-VIRTIOSND" not in log
                or "virtiosndd: slot " not in log
                or "virtio-snd: mmio" in log
                or "FAIL-VIRTIOSND" in log):
            raise SystemExit("virtiosndd test failed")


if __name__ == "__main__":
    run()
