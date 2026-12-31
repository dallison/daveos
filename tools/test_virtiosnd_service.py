#!/usr/bin/env python3
"""Verify userspace virtiosndd (/dev/pcm0) playback and drvd restart in QEMU."""

import struct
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
trap 'echo "line $LINENO FAIL-VIRTIOSND"; echo END-VIRTIOSND' ERR
until /bin/flight status | grep -q '^sound .*online'; do sleep 0.05; done
dd if=/sound.raw of=/dev/pcm0 bs=1920 count=64
sleep 0.25
pid=$(pidof virtiosndd)
kill -9 "$pid"
until newpid=$(pidof virtiosndd) && test -n "$newpid" && test "$newpid" != "$pid"; do
    sleep 0.05
done
dd if=/sound.raw of=/dev/pcm0 bs=2048 count=64
# Exercise writes spanning several periods. The extra third write pushes
# the checked data past the WAV backend's buffered file writes.
dd if=/sound.raw of=/dev/pcm0 bs=8192 count=3
sleep 0.25
echo PASS-VIRTIOSND
echo END-VIRTIOSND
"""


def run() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        dtb = Path(tmp) / "bootargs.dtb"
        wav = Path(tmp) / "playback.wav"
        # Unique stereo frames expose inserted silence, drops and repeats.
        # BBC writes 480 frames at a time, Doom writes 512.
        samples = b"".join(struct.pack("<hh", i, -i - 1) for i in range(32768))
        fs = shell_image(root, "/snd-test.sh")
        try:
            install_path(fs, "sound.raw", samples)
            install_path(fs, "snd-test.sh", GUEST, 0o755)
            install_path(fs, "snd-check.sh", CHECK, 0o755)
            fs.finish(str(root))
        finally:
            fs.close()
        log = boot(
            root,
            dtb,
            64,
            stop=b"END-VIRTIOSND",
            extra_qemu_args=("-audiodev", f"wav,id=snd0,path={wav},out.frequency=48000",
                             "-device", "virtio-sound-device,audiodev=snd0"),
        )
        print(log)
        if ("PASS-VIRTIOSND" not in log
                or "virtio-snd: mmio" in log
                or "FAIL-VIRTIOSND" in log):
            raise SystemExit("virtiosndd test failed")
        # boot() stops QEMU at the marker, before it fixes the WAV length.
        capture = wav.read_bytes()
        for frames, count in ((480, 64), (512, 64), (2048, 2)):
            expected = samples[:frames * count * 4]
            start = capture.find(expected[:128])
            if start < 0:
                raise SystemExit(f"{frames} frames/write: missing ramp")
            actual = capture[start:start + len(expected)]
            if actual != expected:
                mismatch = next(i for i in range(0, len(expected), 4)
                                if actual[i:i + 4] != expected[i:i + 4])
                raise SystemExit(
                    f"{frames} frames/write: discontinuity at frame {mismatch // 4}, "
                    f"expected {expected[mismatch:mismatch + 4].hex()}, "
                    f"got {actual[mismatch:mismatch + 4].hex() or 'EOF'}")
            capture = capture[start + len(expected):]


if __name__ == "__main__":
    run()
