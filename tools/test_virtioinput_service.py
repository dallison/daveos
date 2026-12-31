"""QMP keyboard, relative mouse and absolute tablet events through virtioinputd."""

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
if test "$device" != none; then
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


def run(device: str) -> None:
    print("virtio-input:", device)
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        fs = shell_image(root, "/input-start.sh")
        try:
            install_path(fs, "input-start.sh", START, 0o755)
            install_path(fs, "input-check.sh", f"device={device}\n".encode() + CHECK, 0o755)
            install_path(fs, "input-test", Path("bazel-bin/user/services/input_test").read_bytes(),
                         0o755)
            fs.finish(str(root))
        finally:
            fs.close()
        callbacks = []
        args = ()
        if device != "none":
            qmp = Path(tmp) / "qmp"
            args = ("-qmp", f"unix:{qmp},server=on,wait=off", "-device",
                    "virtio-keyboard-device", "-device", f"virtio-{device}-device")
            kind, x, y = ("abs", 12345, 23456) if device == "tablet" else ("rel", 23, -17)
            press = [key("shift", True), key("a", True),
                     {"type": kind, "data": {"axis": "x", "value": x}},
                     {"type": kind, "data": {"axis": "y", "value": y}}, button(True)]
            callbacks.append((b"INPUT-TEST-PRESS", lambda: inject(qmp, press)))
            for i in range(4):
                release = [key("a", False), key("shift", False), button(False)] if i == 0 else []
                events = release + [key("b", True), key("b", False)] * 10
                callbacks.append((f"INPUT-TEST-BATCH-{i}".encode(),
                                  lambda events=events: inject(qmp, events)))
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"-VIRTIO-INPUT",
                   extra_qemu_args=args, on_markers=tuple(callbacks))
        print(log)
        if ("PASS-VIRTIO-INPUT" not in log or "fault: pid" in log or
                "kernel sync exception" in log):
            raise SystemExit(f"virtio-input {device} failed")


if __name__ == "__main__":
    for kind in ("tablet", "mouse", "none"):
        run(kind)
