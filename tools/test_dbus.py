"""Boot disposable Flight images after building //:kernel and //:rootfs_img.

Run from the repository root with python3 tools/test_dbus.py. The regular
smoke image bypasses Flight, so it cannot test module/service startup.
"""

from pathlib import Path
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, replace_flight_field, shell_image


SCRIPT = b"""\
exec >/dev/console 2>&1
# The console and dbus are independent Flight services.
sleep 1
/bin/dbus_probe || exit 1
/bin/dbus_probe --edge || exit 1
if /sbin/rmmod dbus; then
    echo "unexpected unload of a live bus"
    exit 1
fi
/bin/dbus_probe || exit 1
/bin/demo/nonblock_demo || exit 1
/bin/unix_fanout || exit 1
/bin/demo/zygote_demo || exit 1
/bin/demo/posix267_demo || exit 1
echo DBUS-TEST-PASS
"""

# In a second snapshot Flight still starts the console, but won't race us
# restarting the adapter. Use bash for the child PIDs and wait statuses.
LIFECYCLE = b"""\
exec >/dev/console 2>&1
exec /bin/bash /dbus-restart.sh
"""

RESTART = b"""\
set -e
/sbin/insmod /lib/modules/dbus.ko
/bin/davebusd &
adapter=$!
sleep 1
if /bin/davebusd; then exit 1; fi
/bin/dbus_probe
identity=$(cat /etc/machine-id)
test "${#identity}" = 32
kill -9 "$adapter"
wait "$adapter" || test "$?" = 137
/sbin/rmmod dbus
/sbin/insmod /lib/modules/dbus.ko
/bin/davebusd &
adapter=$!
sleep 1
/bin/dbus_probe
test "$identity" = "$(cat /etc/machine-id)"
kill -TERM "$adapter"
wait "$adapter"
/sbin/rmmod dbus
echo DBUS-RESTART-PASS
"""


def check(*, restart: bool) -> None:
    marker = b"DBUS-RESTART-PASS" if restart else b"DBUS-TEST-PASS"
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        image = shell_image(root, "/dbus-test.sh")
        try:
            if restart:
                config = Path("etc/flight/core/dbus.yaml")
                service = replace_flight_field(config.read_text(), "autostart", "dbus", "[]")
                install_path(image, f"etc/flight/{config.name}", service.encode())
                install_path(image, "dbus-restart.sh", RESTART, 0o755)
            install_path(image, "dbus-test.sh", LIFECYCLE if restart else SCRIPT, 0o755)
            image.finish(str(root))
        finally:
            image.close()
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=marker)
    print(log)
    # Guest commands check exit statuses. Kernel and console writes can
    # interleave on SMP, so don't parse incidental insmod/rmmod diagnostics.
    if (marker.decode() not in log or log.count("dbus_probe: PASS") != (2 if restart else 3)
            or "fault: pid" in log):
        raise SystemExit("D-Bus startup or guest regression failed")


if __name__ == "__main__":
    check(restart=False)
    check(restart=True)
