"""QMP keyboard, mouse and tablet tests for virtioinputd and usbhidd.

Run with Flight, kernel_services and xHCI enabled and input_test built.
Use separate QEMU boots for each bus (QMP routes to the active devices),
then exercise both producer classes together on the same event0 descriptor.
"""

import json
from pathlib import Path
import socket
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, shell_image


START = b"""\
exec >/dev/console 2>&1
exec /bin/bash /input-check.sh
"""

CHECK = b"""\
set -e
trap 'echo "line $LINENO FAIL-VIRTIO-INPUT"' ERR
until /bin/flight status | grep -q '^input .*online .*online'; do sleep 0.05; done
driver=$(pidof virtioinputd)
test -n "$driver"
if test "$bus" = usb; then
    # Flight readiness only means the loops are running. Wait for both
    # interface claims in this generation, not just a new process.
    wait_hid() {
        for kind in keyboard "$device"; do
            until test "$(grep -c "usbhidd: $kind ready" /var/log/syslog)" -ge "$1"; do
                sleep 0.05
            done
        done
    }
    until /bin/flight status | grep -q '^usb .*online .*online'; do sleep 0.05; done
    hid=$(pidof usbhidd)
    hcd=$(pidof xhcid)
    hub=$(pidof usbd)
    exec 8</dev/input/event0
    # The disposable shell replaces getty, including its deferred-boot trigger.
    echo 'Input test login: '
    wait_hid 1
    /input-test "$device" "$hid" usb
    until new=$(pidof usbhidd) && test -n "$new" && test "$new" != "$hid"; do
        sleep 0.05
    done
    wait_hid 2
    /input-test usb-restart "$device"
    test "$(pidof usbhidd)" = "$new"
    test "$(pidof xhcid)" = "$hcd"
    test "$(pidof usbd)" = "$hub"
    test "$(pidof virtioinputd)" = "$driver"
elif test "$device" != none; then
    exec 8</dev/input/event0
    /input-test "$device" "$driver"
    until new=$(pidof virtioinputd) && test -n "$new" && test "$new" != "$driver"; do
        sleep 0.05
    done
    # A new PID precedes queue initialization and IRQ attachment.
    sleep 0.15
    /input-test restart
    test "$(pidof virtioinputd)" = "$new"
    exec 8<&-
fi
/bin/flight stop input
while pidof virtioinputd >/dev/null; do sleep 0.05; done
if test "$bus" = usb; then
    /bin/flight stop usb
    for daemon in usbhidd usbstoraged usbd xhcid; do
        while pidof "$daemon" >/dev/null; do sleep 0.05; done
    done
    /input-test producers
    exec 8<&-
fi
/input-test grants
echo PASS-VIRTIO-INPUT
"""


def key(name: str, down: bool) -> dict:
    return {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": name}}}


def button(down: bool) -> dict:
    return {"type": "btn", "data": {"down": down, "button": "left"}}


def inject(path: Path, events: list[dict]) -> None:
    with socket.socket(socket.AF_UNIX) as client:
        client.settimeout(1)
        client.connect(str(path))
        with client.makefile("rb") as stream:
            if "QMP" not in json.loads(stream.readline()):
                raise RuntimeError("missing QMP greeting")
            for cmd in ({"execute": "qmp_capabilities"},
                        {"execute": "input-send-event", "arguments": {"events": events}}):
                client.sendall(json.dumps(cmd).encode() + b"\n")
                while "event" in (reply := json.loads(stream.readline())):
                    pass
                if "return" not in reply:
                    raise RuntimeError(reply)


def motion(device: str, restart: bool = False) -> list[dict]:
    if device == "tablet":
        kind = "abs"
        x, y = (4321, 8765) if restart else (12345, 23456)
    else:
        kind = "rel"
        x, y = (-13, 19) if restart else (23, -17)
    return [{"type": kind, "data": {"axis": "x", "value": x}},
            {"type": kind, "data": {"axis": "y", "value": y}}]


def run(device: str, bus: str = "virtio") -> None:
    print(f"{bus}-input:", device)
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        fs = shell_image(root, "/input-start.sh")
        try:
            install_path(fs, "input-start.sh", START, 0o755)
            config = f"bus={bus}\ndevice={device}\n".encode()
            install_path(fs, "input-check.sh", config + CHECK, 0o755)
            install_path(fs, "input-test", Path("bazel-bin/user/services/input_test").read_bytes(),
                         0o755)
            fs.finish(str(root))
        finally:
            fs.close()
        callbacks = []
        args = ()
        if device != "none":
            qmp = Path(tmp) / "qmp"
            args = ("-qmp", f"unix:{qmp},server=on,wait=off")
            press = [key("shift", True), key("a", True), *motion(device), button(True)]
            callbacks.append((b"INPUT-TEST-PRESS", lambda: inject(qmp, press)))
            tap = [key("b", True), key("b", False)]
            release = [key("shift", False), button(False)]
            if bus == "usb":
                args += ("-device", "qemu-xhci,id=xhci", "-device", "usb-kbd,bus=xhci.0",
                         "-device", f"usb-{device},bus=xhci.0")
                callbacks.extend([
                    (b"INPUT-TEST-RELEASE-A", lambda: inject(qmp, [key("a", False)])),
                    (b"INPUT-TEST-USB-MOTION", lambda: inject(qmp, release + motion(device, True))),
                    (b"INPUT-TEST-USB-KEY", lambda: inject(qmp, tap)),
                ])
            else:
                args += ("-device", "virtio-keyboard-device", "-device", f"virtio-{device}-device")
                for i in range(4):
                    events = ([key("a", False), *release] if i == 0 else []) + tap * 10
                    callbacks.append((f"INPUT-TEST-BATCH-{i}".encode(),
                                      lambda events=events: inject(qmp, events)))
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"-VIRTIO-INPUT",
                   extra_qemu_args=args, on_markers=tuple(callbacks))
        print(log)
        if ("PASS-VIRTIO-INPUT" not in log or "fault: pid" in log or "iommu: fault" in log or
                "kernel sync exception" in log):
            raise SystemExit(f"{bus}-input {device} failed")


if __name__ == "__main__":
    for kind in ("tablet", "mouse", "none"):
        run(kind)
    for kind in ("tablet", "mouse"):
        run(kind, "usb")
