#!/usr/bin/env python3
"""Report Linux ELF imports that DaveOS shared libraries do not export.

Runs llvm-nm -D --undefined-only on each ELF and diffs the names against
libcdaveos.so, libm.so, libpthread.so, libdl.so, and librt.so. Weak
undefined symbols are listed separately: the loader can leave those at 0.
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

MAPPED_NEEDED = {
    "libc.so.6",
    "libm.so.6",
    "libpthread.so.0",
    "libdl.so.2",
    "librt.so.1",
    "ld-linux-aarch64.so.1",
    "ld-daveos.so",
    "libcdaveos.so",
    "libm.so",
    "libpthread.so",
    "libdl.so",
    "librt.so",
    "libtinfo.so.6",
}

DAVEOS_LIBS = (
    "libcdaveos.so",
    "libm.so",
    "libpthread.so",
    "libdl.so",
    "librt.so",
)


def find_tool(name: str) -> str:
    found = shutil.which(name)
    if found:
        return found
    homebrew = Path("/opt/homebrew/opt/llvm/bin") / name
    if homebrew.is_file():
        return str(homebrew)
    raise SystemExit(f"{name} not found; install LLVM or put it on PATH")


def strip_version(name: str) -> str:
    return name.split("@", 1)[0]


def nm_lines(nm: str, args: list[str], path: Path) -> list[str]:
    out = subprocess.check_output([nm, *args, str(path)], text=True)
    return out.splitlines()


def defined_names(nm: str, path: Path) -> set[str]:
    names: set[str] = set()
    for line in nm_lines(nm, ["-D", "--defined-only"], path):
        parts = line.split()
        if parts:
            names.add(strip_version(parts[-1]))
    return names


def undefined_names(nm: str, path: Path) -> list[tuple[str, str]]:
    items: list[tuple[str, str]] = []
    for line in nm_lines(nm, ["-D", "--undefined-only"], path):
        parts = line.split()
        if not parts:
            continue
        bind = parts[0] if parts[0] in "wWvVuU" else "U"
        items.append((bind, strip_version(parts[-1])))
    return items


def needed_libs(readelf: str, path: Path) -> list[str]:
    out = subprocess.check_output([readelf, "-d", str(path)], text=True)
    needed: list[str] = []
    for line in out.splitlines():
        if "(NEEDED)" not in line:
            continue
        start = line.find("[")
        end = line.find("]", start + 1)
        if start >= 0 and end > start:
            needed.append(line[start + 1 : end])
    return needed


def default_lib_dir() -> Path:
    env = os.environ.get("DAVEOS_LIB_DIR")
    if env:
        return Path(env)
    repo = Path(__file__).resolve().parent.parent
    candidate = repo / "bazel-bin" / "cc" / "lib"
    if candidate.is_dir():
        return candidate
    raise SystemExit(
        "DaveOS shared libraries not found; build //:rootfs_img or pass --lib-dir"
    )


def load_exports(nm: str, lib_dir: Path) -> set[str]:
    exports: set[str] = set()
    missing_libs = []
    for name in DAVEOS_LIBS:
        path = lib_dir / name
        if not path.is_file():
            missing_libs.append(str(path))
            continue
        exports |= defined_names(nm, path)
    if missing_libs:
        raise SystemExit("missing libraries:\n  " + "\n  ".join(missing_libs))
    return exports


def check_elf(
    nm: str,
    readelf: str,
    path: Path,
    exports: set[str],
) -> int:
    print(f"== {path} ==")
    status = 0
    unmapped = [name for name in needed_libs(readelf, path) if name not in MAPPED_NEEDED]
    if unmapped:
        status = 1
        print("unmapped NEEDED:")
        for name in unmapped:
            print(f"  {name}")

    missing: list[str] = []
    weak_missing: list[str] = []
    for bind, name in undefined_names(nm, path):
        if name in exports:
            continue
        if bind in "wWvV":
            weak_missing.append(name)
        else:
            missing.append(name)

    if missing:
        status = 1
        print("missing imports:")
        for name in missing:
            print(f"  {name}")
    else:
        print("missing imports: none")

    if weak_missing:
        print("weak undefined (ok if unused):")
        for name in weak_missing:
            print(f"  {name}")
    return status


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", nargs="+", type=Path, help="Linux ELF file")
    parser.add_argument(
        "--lib-dir",
        type=Path,
        help="directory containing DaveOS shared libraries",
    )
    parser.add_argument(
        "--export-lib",
        action="append",
        default=[],
        type=Path,
        help="extra shared library whose exports satisfy imports",
    )
    parser.add_argument(
        "--export-lib-dir",
        action="append",
        default=[],
        type=Path,
        help="directory of extra shared libraries whose SONAMEs and exports count as present",
    )
    args = parser.parse_args()

    nm = find_tool("llvm-nm")
    readelf = find_tool("llvm-readelf")
    lib_dir = args.lib_dir if args.lib_dir is not None else default_lib_dir()
    exports = load_exports(nm, lib_dir)
    extra_libs = list(args.export_lib)
    for directory in args.export_lib_dir:
        if not directory.is_dir():
            raise SystemExit(f"export library directory not found: {directory}")
        for path in sorted(directory.iterdir()):
            if path.is_file() and ".so" in path.name:
                extra_libs.append(path)
                MAPPED_NEEDED.add(path.name)
    for path in args.elf:
        sibling = path.parent / "libtinfo.so.6"
        if sibling.is_file() and sibling not in extra_libs:
            extra_libs.append(sibling)
    for path in extra_libs:
        if not path.is_file():
            raise SystemExit(f"export library not found: {path}")
        exports |= defined_names(nm, path)
        MAPPED_NEEDED.add(path.name)

    status = 0
    for path in args.elf:
        if not path.is_file():
            print(f"{path}: not found", file=sys.stderr)
            status = 1
            continue
        status |= check_elf(nm, readelf, path, exports)
    return status


if __name__ == "__main__":
    sys.exit(main())
