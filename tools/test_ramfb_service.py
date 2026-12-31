"""Exercise Flight's real ramfbd and davewm in disposable QEMU images.

Run from the repository root with the framebuffer service and desktop enabled
after building //:kernel //:rootfs_img //user/services:ramfb_test and
//user/services:hdmi_mode_test.
"""

from pathlib import Path
import re
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, shell_image


START = b"""\
exec >/dev/console 2>&1
exec /bin/bash /ramfb-check.sh
"""

CHECK = b"""\
set -e
trap 'echo RAMFB-TEST-FAIL line $LINENO; echo RAMFB-TEST-END' ERR
mode=%s
log=/tmp/davewm.log
if test "$mode" = headless; then
  expected="no /dev/fb0; waiting"
else
  expected="native Key roundtrip ok"
fi
for i in {1..100}; do
  if grep -q "$expected" "$log" 2>/dev/null; then break; fi
  sleep 0.02
done
cat "$log"
grep -q "$expected" "$log"
pidof davewm
if test "$mode" = headless; then
  test ! -e /dev/fb0
  /hdmi_mode_test
else
  grep -q "fb 2560x1920 stride=10240" "$log"
  if test -f /lib/modules/hdmi.ko && /sbin/insmod /lib/modules/hdmi.ko; then
    echo 'kernel module took a claimed framebuffer'
    false
  fi
  /ramfb_test "$mode" $(pidof ramfbd) $(pidof davewm)
  grep -q "framebuffer reopened" "$log"
  pidof ramfbd
fi
echo RAMFB-TEST-PASS
echo RAMFB-TEST-END
"""


def check(mode: str) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        image = shell_image(root, "/ramfb-start.sh")
        try:
            client = Path("bazel-bin/user/services/ramfb_test").read_bytes()
            install_path(image, "ramfb_test", client, 0o755)
            if mode == "headless":
                policy = Path("bazel-bin/user/services/hdmi_mode_test").read_bytes()
                install_path(image, "hdmi_mode_test", policy, 0o755)
            install_path(image, "ramfb-start.sh", START, 0o755)
            install_path(image, "ramfb-check.sh", CHECK % mode.encode(), 0o755)
            image.finish(str(root))
        finally:
            image.close()
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"RAMFB-TEST-END",
                   extra_bootargs="" if mode == "headless" else "daveos.hdmi=1",
                   extra_qemu_args=("-device", "ramfb") if mode == "scanout" else ())
    print(log)
    if mode == "headless" and "HDMI-MODE-PASS" not in log:
        raise SystemExit("ramfb: HDMI mode policy failed")
    if "RAMFB-TEST-PASS" not in log or re.search(
        r"RAMFB-TEST-FAIL|SIG(ILL|SEGV)|kernel sync exception|keeps failing", log
    ):
        raise SystemExit(f"ramfb: {mode} failed")


if __name__ == "__main__":
    for case in ("headless", "scanout", "memory"):
        check(case)
