#!/usr/bin/env python3
"""Copy Chromium's recursive shared libraries into /out/lib.

Skip the glibc SONAMEs DaveOS already redirects to libcdaveos.
"""

from __future__ import annotations

import os
import shutil
import subprocess
from pathlib import Path

SKIP = {
    "libc.so.6",
    "libm.so.6",
    "libpthread.so.0",
    "libdl.so.2",
    "librt.so.1",
    "ld-linux-aarch64.so.1",
    "linux-vdso.so.1",
    "libanl.so.1",
}


def main() -> None:
    libdir = Path("/out/lib")
    libdir.mkdir(parents=True, exist_ok=True)
    seen: set[str] = set()
    queue: list[Path] = []

    def enqueue(path: str | Path) -> None:
        path = Path(path)
        if not path.exists():
            return
        real = path.resolve()
        if path.name in SKIP or real.name in SKIP:
            return
        key = str(real)
        if key in seen:
            return
        seen.add(key)
        queue.append(real)

    enqueue("/usr/lib/chromium/chromium")
    # NSS uses dlopen for its token, database and trust modules. Chromium
    # can paint a page offline without them, then abort on the first TLS
    # connection. Keep the matching Debian integrity files alongside them.
    nss_files = subprocess.check_output(["dpkg-query", "-L", "libnss3"], text=True)
    for entry in nss_files.splitlines():
        module = Path(entry)
        if module.suffix == ".so":
            enqueue(module)
        elif module.suffix == ".chk":
            shutil.copy2(module, libdir / module.name)

    wrapper = Path("/usr/bin/chromium")
    if wrapper.is_file() and wrapper.read_bytes()[:4] == b"\x7fELF":
        enqueue(wrapper)
    daemon = Path("/usr/bin/dbus-daemon")
    if daemon.is_file():
        enqueue(daemon)
        Path("/out/usr/bin").mkdir(parents=True, exist_ok=True)
        shutil.copy2(daemon, "/out/usr/bin/dbus-daemon")

    while queue:
        obj = queue.pop()
        dest = libdir / obj.name
        if obj.name in {"chromium", "dbus-daemon"}:
            pass
        elif not dest.exists():
            shutil.copy2(obj, dest)
            os.chmod(dest, 0o755)
        try:
            out = subprocess.check_output(
                ["ldd", str(obj)], text=True, stderr=subprocess.STDOUT
            )
        except subprocess.CalledProcessError as exc:
            out = exc.output
        for line in out.splitlines():
            line = line.strip()
            if "=>" in line:
                parts = line.split("=>", 1)[1].strip().split()
                if parts and parts[0].startswith("/"):
                    enqueue(parts[0])
            elif line.startswith("/"):
                enqueue(line.split()[0])

    search_dirs = [
        Path("/lib/aarch64-linux-gnu"),
        Path("/usr/lib/aarch64-linux-gnu"),
        Path("/lib"),
        Path("/usr/lib"),
    ]
    present = {p.name for p in libdir.iterdir()}
    for directory in search_dirs:
        if not directory.is_dir():
            continue
        for src in directory.glob("*.so*"):
            if src.name in SKIP or src.name in present:
                continue
            try:
                real = src.resolve()
            except FileNotFoundError:
                continue
            if str(real) in seen:
                shutil.copy2(src, libdir / src.name)
                present.add(src.name)

    print("copied", len(list(libdir.iterdir())), "shared libraries")


if __name__ == "__main__":
    main()
