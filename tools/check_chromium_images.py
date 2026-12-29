"""Check the unchanged browser and sandbox launcher in QEMU and Pi 4 images.

Run from the repo root after building //:rootfs_img and //:rpi4_sd_img.
Uses mtools (also needed to build the Pi image).
"""

import hashlib
from pathlib import Path
import struct
import subprocess
import tempfile

from mkext4 import Ext4Image


BIN = Path("bazel-bin")
SOURCE = Path("user/linux-dyn")
BROWSER = "usr/lib/chromium/chromium"


def check_rootfs(path: Path, digest: str) -> None:
    image = Ext4Image.open(str(path))
    try:
        entries = {name: ino for name, ino, _ in image.walk()}
        data, mode = image.read_file(entries[BROWSER])
        actual = hashlib.sha256(data).hexdigest()
        print(f"{path}: Chromium SHA-256 {actual}")
        if actual != digest or not mode & 0o111:
            raise SystemExit(f"{path}: Chromium changed or not executable")
        launcher, mode = image.read_file(entries["usr/bin/chromium"])
        if (launcher != (SOURCE / "chromium-launcher.sh").read_bytes()
                or not mode & 0o111
                or image.read_symlink(entries["bin/chromium"]) != "../usr/bin/chromium"
                or "etc/chromium.d/daveos-flags" in entries
                or any(flag in launcher for flag in
                       (b"--no-sandbox", b"--single-process", b"--no-zygote"))):
            raise SystemExit(f"{path}: incorrect Chromium launcher or defaults")
    finally:
        image.close()


def check_sd(path: Path, rootfs: Path) -> None:
    with path.open("rb") as sd, rootfs.open("rb") as root:
        mbr = sd.read(512)
        boot_start, boot_count = struct.unpack_from("<II", mbr, 446 + 8)
        root_start, root_count = struct.unpack_from("<II", mbr, 462 + 8)
        if (mbr[510:] != b"\x55\xaa" or not boot_start or not boot_count
                or root_start < boot_start + boot_count
                or root_count * 512 < rootfs.stat().st_size
                or (root_start + root_count) * 512 > path.stat().st_size):
            raise SystemExit("Invalid Pi partition layout")
        sd.seek(root_start * 512)
        while chunk := root.read(8 << 20):
            if sd.read(len(chunk)) != chunk:
                raise SystemExit("Pi SD root partition differs from the checked rootfs")
    with tempfile.TemporaryDirectory() as tmp:
        kernel = Path(tmp) / "kernel.elf"
        subprocess.run(["mcopy", "-i", f"{path}@@{boot_start * 512}",
                        "::kernel.elf", kernel], check=True)
        if kernel.read_bytes() != (BIN / "kernel_rpi4.elf").read_bytes():
            raise SystemExit("Pi SD boot kernel differs from the built kernel")
    print(f"{path}: boot kernel and root partition match")


if __name__ == "__main__":
    expected = hashlib.sha256((SOURCE / "chromium" / BROWSER).read_bytes()).hexdigest()
    pi = BIN / "rpi4_rootfs.img"
    check_rootfs(BIN / "rootfs.img", expected)
    check_rootfs(pi, expected)
    check_sd(BIN / "daveos-rpi4.img", pi)
