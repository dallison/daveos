"""Check the kernel interfaces used by the stock Chromium binary.

Run from the repo root after building //:kernel and //:rootfs_img with
pkg_demos. Pass --bpf-off for images built without kernel_bpf.
"""

import argparse
from pathlib import Path
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, shell_image


SCRIPT = b"""\
exec >/dev/console 2>&1
/bin/demo/linux_threads || exit 1
/bin/demo/mmap_demo --concurrent || exit 1
/bin/demo/clone_demo || exit 1
su -c /bin/demo/ptrace_demo dallison || exit 1
/bin/demo/zygote_demo || exit 1
/bin/demo/vfork_demo || exit 1
/bin/demo/ns_demo || exit 1
su -c /bin/demo/ns_demo dallison || exit 1
/bin/demo/landlock_demo || exit 1
/bin/demo/thread_demo checkmq || exit 1
/bin/demo/seccomp_demo%s || exit 1
/bin/tcptest || exit 1
echo CHROMIUM-ABI-PASS
"""


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bpf-off", action="store_true",
                        help="require seccomp to be unavailable")
    args = parser.parse_args()
    script = SCRIPT % (b" --bpf-off" if args.bpf_off else b"")
    marker = "SECCOMP_OFF_OK" if args.bpf_off else "SECCOMP_OK"
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        image = shell_image(root, "/chromium-abi.sh")
        try:
            install_path(image, "chromium-abi.sh", script, 0o755)
            image.finish(str(root))
        finally:
            image.close()
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"CHROMIUM-ABI-PASS")
    print(log)
    if marker not in log or "CHROMIUM-ABI-PASS" not in log or "fault: pid" in log:
        raise SystemExit("Chromium ABI regression failed")


if __name__ == "__main__":
    main()
