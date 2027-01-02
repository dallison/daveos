"""Run from the repo root with kernel_services, Flight and xHCI enabled.

Build //:kernel //:rootfs_img //user/services:usb_grant_test. Only the
temporary USB image and a disposable clone of the rootfs are writable.
"""

import json
from pathlib import Path
import re
import runpy
import socket
import struct
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, shell_image

SAFETY = runpy.run_path("daveos_config.bzl")["cfg"]("kernel_safety")

START = b"""\
exec >/dev/console 2>&1
echo USB-FLIGHT-CHECK
exec /bin/sh /usb-service.sh
"""

HEAD = b"""\
set -e
T=/bin/demo/usb_demo
# shell_image replaces getty. Flight must come online even before its
# prompt starts deferred xHCI. The same process should claim the disk.
until /bin/flight status | grep -q '^usb .*online .*online'; do sleep 0.05; done
stop_usb() {
  /bin/flight stop usb
  # A child can be gone while Flight is still stopping its supervisor.
  until /bin/flight status | grep -q '^usb .*offline .*offline'; do sleep 0.1; done
  for d in xhcid usbd usbhidd usbstoraged; do
    while pidof "$d" >/dev/null; do sleep 0.05; done
  done
  if true 2>/dev/null </dev/sda; then exit 1; fi
  if true 2>/dev/null </dev/sda1; then exit 1; fi
}
"""

GUEST = b"""\
driver=$(pidof usbstoraged)
hid=$(pidof usbhidd)
ps -e -o user,ppid,comm > /run/usb-owners
grep -q "^drv-xhci  *$(pidof drvd:xhcid)  *xhcid$" /run/usb-owners
grep -q "^drv-usb-bus  *$(pidof drvd:usbd)  *usbd$" /run/usb-owners
grep -q "^drv-usb-hid  *$(pidof drvd:usbhidd)  *usbhidd$" /run/usb-owners
grep -q "^drv-usb  *$(pidof drvd:usbstord)  *usbstoraged$" /run/usb-owners
if true 2>/dev/null </dev/sda; then exit 1; fi
echo 'USB test login: '
until true 2>/dev/null </dev/sda3; do sleep 0.05; done
test "$(pidof usbstoraged)" = "$driver"
for part in 1 2 4; do
  if true 2>/dev/null </dev/sda$part; then exit 1; fi
done
# Replace the sparse table with a single partition and rescan via BLKRRPART.
$T service
if true 2>/dev/null </dev/sda3; then exit 1; fi
if test -f /lib/modules/usb_storage.ko && /sbin/insmod /lib/modules/usb_storage.ko; then
  echo 'kernel module took a claimed interface'
  exit 1
fi
$T restart "$driver"
test "$(pidof usbstoraged)" != "$driver"
test "$(pidof usbhidd)" = "$hid"
$T keyboard
kill -9 "$hid"
until pidof -q -o "$hid" usbhidd; do sleep 0.05; done
driver=$(pidof usbstoraged)
for d in usbd xhcid; do
  old=$(pidof "$d")
  $T restart "$old"
  after=$(pidof "$d")
  test -n "$after"
  test "$after" != "$old"
done
for i in 1 2 3; do $T hotplug "$i"; done
test "$(pidof usbstoraged)" = "$driver"
stop_usb
/usb_grant_test
/bin/flight start usb
until true 2>/dev/null </dev/sda1; do sleep 0.05; done
echo USB-RESTART-HID
$T keyboard
stop_usb
echo USB-TEST-PASS
echo USB-TEST-END
"""


def prepare(root: Path, guest: bytes = GUEST) -> None:
    image = shell_image(root, "/usb-start.sh")
    try:
        install_path(image, "usb-start.sh", START, 0o755)
        install_path(image, "usb-service.sh", HEAD + guest, 0o755)
        test = Path("bazel-bin/user/services/usb_grant_test")
        install_path(image, "usb_grant_test", test.read_bytes(), 0o755)
        image.finish(str(root))
    finally:
        image.close()


def qmp_command(path: Path, execute: str, **arguments) -> None:
    with socket.socket(socket.AF_UNIX) as client:
        client.settimeout(1)
        client.connect(str(path))
        with client.makefile("rb") as stream:
            if "QMP" not in json.loads(stream.readline()):
                raise RuntimeError("missing QMP greeting")
            for command in ({"execute": "qmp_capabilities"},
                            {"execute": execute, "arguments": arguments}):
                client.sendall(json.dumps(command).encode() + b"\n")
                while "event" in (reply := json.loads(stream.readline())):
                    pass
                if "return" not in reply:
                    raise RuntimeError(reply)


def check_dma_denial() -> None:
    for stage in ([None, 1, 2] if SAFETY else [1, 2]):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "root.img"
            prepare(root, b"""\
old=$(pidof xhcid)
echo 'DMA test login: '
sleep 1
test "$(pidof xhcid)" = "$old"
if true 2>/dev/null </dev/sda; then exit 1; fi
echo DMA-TEST-END
""")
            log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"DMA-TEST-END",
                       extra_after=b"USB-FLIGHT-CHECK", extra_seconds=70 if SAFETY else 0,
                       smmu_stage=stage, extra_qemu_args=("-device", "qemu-xhci"),
                       extra_bootargs="daveos.test_smmu=deny-erst" if stage == 2 else "")
            print(log)
            if ("DMA-TEST-END" not in log or "kernel sync exception" in log
                    or "xhci: granted" in log or "DMA unisolated" in log):
                raise SystemExit("DMA test guest failed")
            if stage != 2:
                if ((stage == 1 and "iommu: initialization failed" not in log)
                        or log.count("xhci: PCI bus mastering denied") != 1
                        or "iommu: attached" in log or "xhci: crcr" in log):
                    raise SystemExit("incompatible IOMMU did not block PCI DMA")
                continue
            request = re.search(r"test denied ERST sid=(\d+) iova=([0-9a-f]+)", log)
            fault = re.search(r"iommu: fault sid=(\d+) event=16 iova=([0-9a-f]+)", log)
            if not request or not fault or request.groups() != fault.groups():
                raise SystemExit("missing matching SMMUv3 translation fault")


def check_recovery(quarantine: bool) -> None:
    # With an actual disk attached, wait for every generation to serve I/O
    # before killing it. The first replacement outlives drvd's stability timer.
    guest = b"""\
echo 'USB recovery login: '
until true 2>/dev/null </dev/sda; do sleep 0.05; done
echo USB-RECOVERY-START
""" + (b"""\
old=$(pidof xhcid)
kill -9 "$old"
until pidof -q -o "$old" xhcid; do sleep 0.05; done
idle=$(pidof xhcid)
sleep 1
test "$(pidof xhcid)" = "$idle"
stop_usb
/bin/flight start usb
sleep 1
pidof xhcid
if true 2>/dev/null </dev/sda; then exit 1; fi
""" if quarantine else b"""\
$T service
for i in 1 2 3 4 5; do
  old=$(pidof xhcid)
  $T restart "$old"
  test "$(pidof xhcid)" != "$old"
  if test "$i" = 1; then sleep 11; fi
done
kill -9 "$(pidof xhcid)"
sleep 2
if pidof xhcid; then exit 1; fi
if true 2>/dev/null </dev/sda; then exit 1; fi
/bin/flight status
echo USB-EXPLICIT-RESTART
stop_usb
/bin/flight start usb
until true 2>/dev/null </dev/sda; do sleep 0.05; done
""") + b"""\
echo USB-RECOVERY-PASS
echo USB-TEST-END
"""
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        prepare(root, guest)
        disk = Path(tmp) / "usb.img"
        with disk.open("wb") as f:
            f.truncate(16 << 20)
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"USB-TEST-END",
                   extra_bootargs="daveos.test_smmu=quarantine" if quarantine else "",
                   extra_after=b"USB-FLIGHT-CHECK" if SAFETY else b"USB-RECOVERY-START",
                   extra_seconds=(160 if quarantine else 220) if SAFETY else 6,
                   extra_qemu_args=("-device", "qemu-xhci,id=xhci",
                                    "-drive", f"if=none,file={disk},format=raw,id=usb0",
                                    "-device", "usb-storage,bus=xhci.0,drive=usb0"))
        print(log)
        if "USB-RECOVERY-PASS" not in log or "iommu: fault" in log:
            raise SystemExit("USB recovery failed")
        if quarantine:
            if (log.count("xhci: granted") != 1 or log.count("xhci: rebind denied") != 2
                    or not re.search(r"quarantined controller pages=[1-9]", log)
                    or "xhci: revoked" in log):
                raise SystemExit("uncertain DMA shutdown allowed reuse")
        else:
            before, _, after = log.partition("USB-EXPLICIT-RESTART")
            if (before.count("xhci: granted") != 6 or before.count("xhci: revoked") != 6
                    or after.count("xhci: granted") != 1):
                raise SystemExit("safety recovery budget not enforced")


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
        def key():
            qmp_command(qmp, "send-key", keys=[{"type": "qcode", "data": "a"}])

        def remove():
            qmp_command(qmp, "device_del", id="disk")

        def insert():
            qmp_command(qmp, "device_add", driver="usb-storage", id="disk",
                        bus="xhci.0", drive="usb0", removable=True)

        callbacks = [(b"USB-TEST-KEYBOARD", key)]
        for i in range(1, 4):
            callbacks.extend([(f"USB-REMOVE-{i}".encode(), remove),
                              (f"USB-INSERT-{i}".encode(), insert)])
        callbacks.append((b"USB-RESTART-HID", key))
        # Also exercise a routed keyboard below a hub on the compatibility boot.
        keyboard = (("-device", "usb-kbd,bus=xhci.0") if isolated else
                    ("-device", "usb-hub,bus=xhci.0,port=1",
                     "-device", "usb-kbd,bus=xhci.0,port=1.1"))
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"USB-TEST-END",
                   smmu_stage=2 if isolated else None,
                   on_markers=tuple(callbacks),
                   extra_after=b"USB-FLIGHT-CHECK" if SAFETY else b"usb ok",
                   extra_seconds=240 if SAFETY else 20,
                   extra_qemu_args=(
                       "-qmp", f"unix:{qmp},server=on,wait=off",
                       "-device", "qemu-xhci,id=xhci",
                       *keyboard,
                       "-blockdev", f"driver=raw,node-name=usb0,file.driver=file,file.filename={usb}",
                       "-device", "usb-storage,id=disk,bus=xhci.0,drive=usb0,removable=true",
                   ))
        print(log)
        route = "iommu: attached PCI sid=" if isolated else "DMA unisolated"
        if route not in log or "iommu: fault" in log:
            raise SystemExit("unexpected PCI DMA policy or fault")
        # The guest checks BLKGETSIZE64, the changed PID and actual HID
        # events. Concurrent serial writes can interleave daemon banners.
        pages = re.findall(r"xhci: revoked controller sid=\d+ pages=(\d+)", log)
        if ("USB-TEST-PASS" not in log or log.count("USB-TEST-KEYBOARD") != 2
                or "USB-GRANTS-DENIED" not in log or len(pages) != 3
                or "xhci: quarantined" in log or "0" in pages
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
    check_recovery(True)
    if SAFETY:
        check_recovery(False)
    if not SAFETY:
        run(False)
