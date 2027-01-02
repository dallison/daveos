"""Check that davewm leaves nothing behind when the mouse pointer moves.

Boots the real ramfbd, davewm and dave-terminal under QEMU, moves a tablet
over QMP and compares the scanned-out picture, which the guest cannot fake.
Run from the repository root after building //:kernel //:rootfs_img.
"""

import json
from pathlib import Path
import socket
import tempfile
import time
from typing import Optional

from mkext4 import install_path
from test_exec_startup import boot, shell_image


START = b"""\
exec >/dev/console 2>&1
exec /bin/bash /pointer-check.sh
"""

# SIGUSR2 logs davewm in, which opens a terminal running the profile below.
CHECK = b"""\
until grep -q 'roundtrip ok' /tmp/davewm.log 2>/dev/null; do sleep 0.05; done
sleep 0.3
echo POINTER-DESKTOP
sleep 1.8
kill -s USR2 $(pidof davewm)
# Flight restarts the services if the getty stand-in exits.
sleep 60
"""

PROFILE = b"exec /bin/bash /pointer-output.sh\n"

# The same output twice: with the pointer moving over it, then parked.
OUTPUT = b"""\
export PATH=/bin:/sbin:/usr/bin
sleep 0.5
echo POINTER-OUTPUT >/dev/console
for i in {1..3000}; do echo "line $i"; done
echo POINTER-MOVED >/dev/console
sleep 1
for i in {1..3000}; do echo "line $i"; done
echo POINTER-PARKED >/dev/console
sleep 0.8
echo POINTER-END >/dev/console
sleep 10
"""

PARK = (0.97, 0.95)
SCREEN = (2560, 1920)
CARET_WIDTH = 4  # the login field's blinking caret, narrower than any pointer


class Qmp:
    def __init__(self, path: Path) -> None:
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.settimeout(5)
        self.sock.connect(str(path))
        self.stream = self.sock.makefile("rb")
        self.stream.readline()
        self.call("qmp_capabilities")

    def call(self, command: str, **arguments) -> None:
        msg = {"execute": command, "arguments": arguments}
        self.sock.sendall(json.dumps(msg).encode() + b"\n")
        while "event" in (reply := json.loads(self.stream.readline())):
            pass
        if "return" not in reply:
            raise RuntimeError(reply)

    def move(self, x: float, y: float) -> None:
        self.call("input-send-event", events=[
            {"type": "abs", "data": {"axis": axis, "value": int(v * 32767)}}
            for axis, v in (("x", x), ("y", y))])


def read_ppm(path: Path) -> tuple[int, int, bytes]:
    magic, size, _, pixels = path.read_bytes().split(b"\n", 3)
    if magic != b"P6":
        raise RuntimeError("unexpected screendump format")
    width, height = map(int, size.split())
    return width, height, pixels


def changed_box(a: Path, b: Path) -> Optional[tuple[int, int, int, int]]:
    """Bounds (x0, y0, x1, y1) of the pixels that differ, below the menu bar."""
    width, height, old = read_ppm(a)
    if (width, height) != SCREEN or read_ppm(b)[:2] != SCREEN:
        raise RuntimeError("the desktop is not on the screen")
    new = read_ppm(b)[2]
    row = width * 3
    box = None
    for y in range(height // 20, height):  # the bar has a clock
        p, q = old[y * row:(y + 1) * row], new[y * row:(y + 1) * row]
        if p == q:
            continue
        xs = [x for x in range(width) if p[x * 3:x * 3 + 3] != q[x * 3:x * 3 + 3]]
        if box is None:
            box = (xs[0], y, xs[-1], y)
        else:
            box = (min(box[0], xs[0]), box[1], max(box[2], xs[-1]), y)
    return box


def main() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        image = shell_image(root, "/pointer-start.sh")
        try:
            install_path(image, "pointer-start.sh", START, 0o755)
            install_path(image, "pointer-check.sh", CHECK, 0o755)
            install_path(image, "pointer-output.sh", OUTPUT, 0o755)
            install_path(image, "root/.profile", PROFILE, 0o644)
            install_path(image, "etc/profile", PROFILE, 0o644)
            image.finish(str(root))
        finally:
            image.close()
        sock = Path(tmp) / "qmp"
        shots: dict[str, Path] = {}
        qmp: list[Qmp] = []

        def shoot(name: str) -> None:
            time.sleep(0.15)
            shots[name] = Path(tmp) / f"{name}.ppm"
            qmp[0].call("screendump", filename=str(shots[name]))

        def sweep(steps: int) -> None:
            for i in range(steps):
                qmp[0].move(0.2 + 0.6 * i / steps, 0.2 + 0.5 * (i * 7 % steps) / steps)
                time.sleep(0.015)

        def desktop() -> None:
            qmp.append(Qmp(sock))
            qmp[0].move(*PARK)
            shoot("before")
            sweep(30)
            shoot("away")
            qmp[0].move(*PARK)
            shoot("after")

        def output() -> None:
            sweep(40)

        def moved() -> None:
            qmp[0].move(*PARK)
            shoot("moved")

        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"POINTER-END",
                   extra_bootargs="daveos.hdmi=1",
                   extra_qemu_args=("-device", "ramfb", "-device", "virtio-tablet-device",
                                    "-qmp", f"unix:{sock},server=on,wait=off"),
                   on_markers=((b"POINTER-DESKTOP", desktop), (b"POINTER-OUTPUT", output),
                               (b"POINTER-MOVED", moved),
                               (b"POINTER-PARKED", lambda: shoot("parked"))))
        print(log)
        if "parked" not in shots:
            raise SystemExit("pointer: the desktop did not finish")
        if changed_box(shots["before"], shots["away"]) is None:
            raise SystemExit("pointer: it never moved, so this proves nothing")
        for old, new in (("before", "after"), ("moved", "parked")):
            box = changed_box(shots[old], shots[new])
            if box is not None and box[2] - box[0] >= CARET_WIDTH:
                raise SystemExit(f"pointer: {old} and {new} differ within {box}")
        print("POINTER-TEST-PASS")


if __name__ == "__main__":
    main()
