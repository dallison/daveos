"""Run from the repo root with kernel_services, xHCI and no USB storage module.

Uses the built kernel, rootfs, drvd, usbstoraged and usb_demo. Only the
temporary USB image and a disposable clone of the rootfs are writable.
"""

import json
from pathlib import Path
import re
import socket
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, shell_image


START = b"""\
exec >/dev/console 2>&1
exec /bin/bash /usb-service.sh
"""

GUEST = b"""\
set -e
trap 'echo USB-TEST-FAIL line $LINENO; echo USB-TEST-END' ERR
T=/bin/demo/usb_demo
# shell_image replaces getty. Its prompt normally starts deferred xHCI.
echo 'USB test login: '
if (exec 9</dev/sda) 2>/dev/null; then false; fi
/sbin/drvd usb-storage /sbin/usbstoraged &
supervisor=$!
$T service
if test -f /lib/modules/usb_storage.ko && /sbin/insmod /lib/modules/usb_storage.ko; then
  echo 'kernel module took a claimed interface'
  false
fi
driver=$(pidof usbstoraged)
$T restart "$driver"
test "$(pidof usbstoraged)" != "$driver"
$T keyboard
kill -TERM "$supervisor"
wait "$supervisor"
if (exec 9</dev/sda) 2>/dev/null; then false; fi
if (exec 9</dev/sda1) 2>/dev/null; then false; fi
echo USB-TEST-PASS
echo USB-TEST-END
"""


def prepare(root: Path) -> None:
    image = shell_image(root, "/usb-start.sh")
    try:
        install_path(image, "usb-start.sh", START, 0o755)
        install_path(image, "usb-service.sh", GUEST, 0o755)
        image.finish(str(root))
    finally:
        image.close()


def send_key(path: Path) -> None:
    with socket.socket(socket.AF_UNIX) as client:
        client.settimeout(1)
        client.connect(str(path))
        with client.makefile("rb") as stream:
            if "QMP" not in json.loads(stream.readline()):
                raise RuntimeError("missing QMP greeting")
            for command in ({"execute": "qmp_capabilities"},
                            {"execute": "send-key", "arguments": {
                                "keys": [{"type": "qcode", "data": "a"}]}}):
                client.sendall(json.dumps(command).encode() + b"\n")
                while "event" in (reply := json.loads(stream.readline())):
                    pass
                if "return" not in reply:
                    raise RuntimeError(reply)


def run() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        prepare(root)
        usb = Path(tmp) / "storage.img"
        qmp = Path(tmp) / "qmp"
        with usb.open("wb") as disk:
            disk.truncate(16 << 20)
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"USB-TEST-END",
                   on_marker=(b"USB-TEST-KEYBOARD", lambda: send_key(qmp)),
                   extra_qemu_args=(
                       "-qmp", f"unix:{qmp},server=on,wait=off",
                       "-device", "qemu-xhci,id=xhci",
                       "-device", "usb-kbd,bus=xhci.0",
                       "-drive", f"if=none,file={usb},format=raw,id=usb0",
                       "-device", "usb-storage,bus=xhci.0,drive=usb0,removable=true",
                   ))
        print(log)
        # The guest checks BLKGETSIZE64, the changed PID and actual HID
        # events. Concurrent serial writes can interleave daemon banners.
        if ("USB-TEST-PASS" not in log or "USB-TEST-KEYBOARD" not in log
                or re.search(r"USB-TEST-FAIL|usb-storage: ready|kernel sync exception|"
                             r"fault: pid|keyboard setup failed", log)):
            raise SystemExit("USB service or keyboard enumeration failed")
        with usb.open("rb") as disk:
            mbr = disk.read(512)
            marker = disk.read(512)
            data = disk.read(65 * 512)
        if (mbr[510:] != b"\x55\xaa" or mbr[450] != 0x83
                or int.from_bytes(mbr[454:458], "little") != 1
                or int.from_bytes(mbr[458:462], "little") != 32767
                or not marker.startswith(b"daveos-usb")
                or data != bytes((i + (i >> 8)) & 255 for i in range(65 * 512))):
            raise SystemExit("unexpected USB image contents after flush and restart")


if __name__ == "__main__":
    run()
