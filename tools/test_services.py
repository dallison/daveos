"""Test userspace driver services in disposable QEMU images.

Needs a build with kernel_services enabled in daveos_config.bzl:

  bazel build //:kernel //:rootfs_img //kernel/modules/gpio:gpio_ko \\
      //user/services:all

Run from the repository root with python3 tools/test_services.py. The same
device checks and benchmark run against gpio.ko and then against gpiod.
"""

from pathlib import Path
import re
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, shell_image

BINARIES = {
    "sbin/drvd": "user/services/drvd",
    "sbin/gpiod": "user/services/gpiod",
    "bin/demo/service_demo": "user/services/service_demo",
    "lib/modules/gpio.ko": "kernel/modules/gpio/gpio.ko",
}

COMPARE = b"""\
exec >/dev/console 2>&1
exec /bin/bash /services-compare.sh
"""

COMPARE_BASH = b"""\
set -e
trap 'echo SERVICES-TEST-FAIL line $LINENO' ERR
T=/bin/demo/service_demo
mem() { echo "mem $1: $(grep MemFree /proc/meminfo)"; }

# Let Flight finish starting, so that it does not disturb the benchmark.
sleep 1.5
mem idle
/sbin/insmod /lib/modules/gpio.ko
mem module
$T device
$T bench module
# The two backends exclude each other.
if /sbin/drvd gpio /sbin/gpiod; then false; fi
$T bench module
/sbin/rmmod gpio
if (exec 9<>/dev/gpiochip0) 2>/dev/null; then false; fi

/sbin/drvd gpio /sbin/gpiod &
drvd=$!
sleep 0.2
mem service
$T device
$T bench service
if /sbin/insmod /lib/modules/gpio.ko; then false; fi
$T bench service
/bin/demo/gpio_demo
$T stale
kill -TERM $drvd
wait $drvd
if (exec 9<>/dev/gpiochip0) 2>/dev/null; then false; fi

# A supervisor that dies without cleaning up takes the driver with it.
/sbin/drvd gpio /sbin/gpiod &
drvd=$!
sleep 0.2
$T device
kill -KILL $drvd
wait $drvd || test $? = 137
sleep 0.2
if (exec 9<>/dev/gpiochip0) 2>/dev/null; then false; fi
if ps | grep -q '[g]piod'; then false; fi

# A driver that never starts is not restarted forever.
if /sbin/drvd gpio /nonexistent; then false; fi

/sbin/insmod /lib/modules/gpio.ko
$T device
/sbin/rmmod gpio
echo SERVICES-TEST-PASS
"""

FAULTS = b"""\
exec >/dev/console 2>&1
# The leak check reads MemFree, which Flight is still using up at first.
sleep 2
/bin/demo/service_demo faults && echo SERVICES-TEST-PASS || echo SERVICES-TEST-FAIL
"""


def run(script: bytes, extra: dict[str, bytes], **kwargs) -> str:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        image = shell_image(root, "/services-test.sh")
        try:
            for dest, src in BINARIES.items():
                install_path(image, dest, (Path("bazel-bin") / src).read_bytes(), 0o755)
            for dest, data in extra.items():
                install_path(image, dest, data, 0o755)
            install_path(image, "services-test.sh", script, 0o755)
            image.finish(str(root))
        finally:
            image.close()
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"SERVICES-TEST-", **kwargs)
    print(log)
    if "SERVICES-TEST-PASS" not in log or re.search(r"fault: pid|kernel sync exception", log):
        raise SystemExit("userspace service test failed")
    return log


if __name__ == "__main__":
    run(COMPARE, {"services-compare.sh": COMPARE_BASH})
    # The request timeout itself is 5 seconds.
    run(FAULTS, {}, extra_after=b"waiting for the 5 s request timeout", extra_seconds=6)
