"""Run after building //:kernel //:rootfs_img in safety mode.

Ordinary unaligned data accesses must work (SCTLR_EL1.A clear), while
SA/SA0 keep SP-based accesses 16-byte aligned. QEMU TCG's Cortex-A72
model does not enforce SA0 at EL0, so this checks the SCTLR read-back
logged on each CPU plus a Bash fork, whose make_child path stores eight
bytes at offset 12 of a malloc'd block.
"""

from pathlib import Path
import runpy
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, shell_image

GUEST = b"""\
exec >/dev/console 2>&1
echo ALIGNMENT-START
/bin/bash -c '/bin/sh -c "exit 0" && echo BASH-FORK-OK' || exit 1
echo ALIGNMENT-END
"""


def main() -> None:
    if not runpy.run_path("daveos_config.bzl")["cfg"]("kernel_safety"):
        raise SystemExit("requires kernel_safety")
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        root = directory / "root.img"
        image = shell_image(root, "/alignment.sh")
        try:
            install_path(image, "alignment.sh", GUEST, 0o755)
            image.finish(str(root))
        finally:
            image.close()
        log = boot(root, directory / "args.dtb", 64, stop=b"ALIGNMENT-END",
                   extra_after=b"ALIGNMENT-START", extra_seconds=20,
                   extra_qemu_args=("-no-reboot",))
    print(log)
    if not all(marker in log for marker in (
            "SA=1 SA0=1 A=0", "BASH-FORK-OK", "ALIGNMENT-END")):
        raise SystemExit("safety alignment regression")


if __name__ == "__main__":
    main()
