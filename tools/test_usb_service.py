"""Run from the repo root with kernel_services, Flight and xHCI enabled.

Uses the built kernel, rootfs, drvd, usbstoraged and usb_demo. Only the
temporary USB image and a disposable clone of the rootfs are writable.
"""

import json
from pathlib import Path
import re
import socket
import struct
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
# shell_image replaces getty. Flight must come online even before its
# prompt starts deferred xHCI. The same process should claim the disk.
until /bin/flight status | grep -q '^usb .*online .*online'; do sleep 0.05; done
driver=$(pidof usbstoraged)
if (exec 9</dev/sda) 2>/dev/null; then false; fi
echo 'USB test login: '
until (exec 9</dev/sda3) 2>/dev/null; do sleep 0.05; done
test "$(pidof usbstoraged)" = "$driver"
for part in 1 2 4; do
  if (exec 9</dev/sda$part) 2>/dev/null; then false; fi
done
# Replace the sparse table with a single partition and rescan via BLKRRPART.
$T service
if (exec 9</dev/sda3) 2>/dev/null; then false; fi
if test -f /lib/modules/usb_storage.ko && /sbin/insmod /lib/modules/usb_storage.ko; then
  echo 'kernel module took a claimed interface'
  false
fi
$T restart "$driver"
test "$(pidof usbstoraged)" != "$driver"
$T keyboard
/bin/flight stop usb
while pidof usbstoraged >/dev/null; do sleep 0.05; done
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


def check_dma_denial() -> None:
    # Use two separate guests. Neither one should get as far as USB I/O.
    for stage in (1, 2):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "root.img"
            image = shell_image(root, "/dma-test.sh")
            try:
                install_path(image, "dma-test.sh", b"""\
exec >/dev/console 2>&1
echo 'DMA test login: '
sleep 0.5
echo DMA-TEST-END
""", 0o755)
                image.finish(str(root))
            finally:
                image.close()
            log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"DMA-TEST-END",
                       smmu_stage=stage, extra_qemu_args=("-device", "qemu-xhci"),
                       extra_bootargs="daveos.test_smmu=deny-erst" if stage == 2 else "")
            print(log)
            if "DMA-TEST-END" not in log or "kernel sync exception" in log:
                raise SystemExit("DMA test guest failed")
            if stage == 1:
                if ("iommu: initialization failed" not in log
                        or "xhci: PCI bus mastering denied" not in log
                        or "iommu: attached" in log or "xhci: crcr" in log):
                    raise SystemExit("incompatible IOMMU did not block PCI DMA")
                continue
            request = re.search(r"test denied ERST sid=(\d+) iova=([0-9a-f]+)", log)
            fault = re.search(r"iommu: fault sid=(\d+) event=16 iova=([0-9a-f]+)", log)
            if not request or not fault or request.groups() != fault.groups():
                raise SystemExit("missing matching SMMUv3 translation fault")


def run(isolated: bool) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        prepare(root)
        usb = Path(tmp) / "storage.img"
        qmp = Path(tmp) / "qmp"
        with usb.open("wb") as disk:
            disk.truncate(16 << 20)
            # Only slot 3 is usable. Exercise zero, overflowing and
            # past-end ranges without renumbering the remaining entry.
            mbr = bytearray(512)
            mbr[510:] = b"\x55\xaa"
            entries = ((0, 1), (1, 0xffffffff), (8, 16), (32768, 1))
            for i, (start, count) in enumerate(entries):
                mbr[450 + 16 * i] = 0x83
                struct.pack_into("<II", mbr, 454 + 16 * i, start, count)
            disk.write(mbr)
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"USB-TEST-END",
                   smmu_stage=2 if isolated else None,
                   on_marker=(b"USB-TEST-KEYBOARD", lambda: send_key(qmp)),
                   extra_qemu_args=(
                       "-qmp", f"unix:{qmp},server=on,wait=off",
                       "-device", "qemu-xhci,id=xhci",
                       "-device", "usb-kbd,bus=xhci.0",
                       "-drive", f"if=none,file={usb},format=raw,id=usb0",
                       "-device", "usb-storage,bus=xhci.0,drive=usb0,removable=true",
                   ))
        print(log)
        route = "iommu: attached PCI sid=" if isolated else "DMA unisolated"
        if route not in log or "iommu: fault" in log:
            raise SystemExit("unexpected PCI DMA policy or fault")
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
    run(True)
    check_dma_denial()
    run(False)
