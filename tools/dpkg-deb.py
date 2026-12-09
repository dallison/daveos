#!/usr/bin/env python3
"""Build a Debian binary package that /bin/dpkg can install on DaveOS.

  dpkg-deb --build DIR [ARCHIVE]
      DIR contains DEBIAN/control and the payload tree (usr/bin/..., and so on).

  dpkg-deb --compile FILE --name PKG --version VER --output ARCHIVE
      Compile FILE with davecc for aarch64 DaveOS and pack it as usr/bin/PKG.
      --davecc PATH selects the compiler. The default is $DAVECC, then
      ../c_compiler/bin/davecc next to this repo.

The archive is a Debian 2.0 .deb: ar members debian-binary, control.tar.gz,
and data.tar.gz. data.tar uses the GNU format so long paths match dpkg-deb.
"""

from __future__ import annotations

import argparse
import gzip
import hashlib
import io
import os
import subprocess
import sys
import tarfile
import time


def die(msg: str) -> None:
    print(f"dpkg-deb: {msg}", file=sys.stderr)
    sys.exit(1)


def ar_member(name: str, data: bytes) -> bytes:
    if not name.endswith("/"):
        name += "/"
    if len(name) > 16:
        die(f"ar name too long: {name}")
    header = bytearray(60)
    header[0:16] = name.encode().ljust(16)
    header[16:28] = f"{int(time.time()):<12}".encode()
    header[28:34] = b"0     "
    header[34:40] = b"0     "
    header[40:48] = b"100644  "
    header[48:58] = f"{len(data):<10}".encode()
    header[58:60] = b"`\n"
    pad = b"\n" if (len(data) & 1) else b""
    return bytes(header) + data + pad


def gzip_bytes(data: bytes) -> bytes:
    buf = io.BytesIO()
    with gzip.GzipFile(fileobj=buf, mode="wb", mtime=0) as z:
        z.write(data)
    return buf.getvalue()


def tar_bytes(members: list[tuple[str, bytes | None, int, str | None]]) -> bytes:
    """Each member is (arcname, file bytes or None, mode, symlink target or None).

    A directory has data None and link None. A symlink has data None and a target.
    """
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.GNU_FORMAT) as tar:
        for name, data, mode, link in members:
            info = tarfile.TarInfo(name)
            info.mtime = 0
            info.uid = 0
            info.gid = 0
            info.uname = "root"
            info.gname = "root"
            info.mode = mode
            if link is not None:
                info.type = tarfile.SYMTYPE
                info.linkname = link
                tar.addfile(info)
            elif data is None:
                info.type = tarfile.DIRTYPE
                tar.addfile(info)
            else:
                info.size = len(data)
                info.type = tarfile.REGTYPE
                tar.addfile(info, io.BytesIO(data))
    return buf.getvalue()


def read_control(path: str) -> str:
    with open(path, "r", encoding="utf-8") as f:
        text = f.read()
    if "Package:" not in text or "Version:" not in text:
        die(f"{path} needs Package and Version")
    if not text.endswith("\n"):
        text += "\n"
    return text


def md5sums(files: list[tuple[str, bytes]]) -> str:
    lines = []
    for name, data in files:
        digest = hashlib.md5(data).hexdigest()
        lines.append(f"{digest}  {name}")
    return "\n".join(lines) + ("\n" if lines else "")


def walk_payload(src: str):
    """Return tar members for everything under src except DEBIAN/."""
    members = []
    dirs = []
    files = []
    for dirpath, dirnames, filenames in os.walk(src):
        dirnames[:] = [d for d in dirnames if not (dirpath == src and d == "DEBIAN")]
        for d in dirnames:
            full = os.path.join(dirpath, d)
            rel = os.path.relpath(full, src).replace(os.sep, "/")
            dirs.append(rel)
        for name in filenames:
            full = os.path.join(dirpath, name)
            rel = os.path.relpath(full, src).replace(os.sep, "/")
            files.append((rel, full))
    for rel in sorted(dirs):
        mode = os.lstat(os.path.join(src, rel)).st_mode & 0o7777
        members.append((f"./{rel}", None, mode or 0o755, None))
    file_bytes = []
    for rel, full in sorted(files):
        st = os.lstat(full)
        mode = st.st_mode & 0o7777
        if mode == 0:
            mode = 0o644
        if os.path.islink(full):
            members.append((f"./{rel}", None, mode or 0o777, os.readlink(full)))
        else:
            with open(full, "rb") as f:
                data = f.read()
            members.append((f"./{rel}", data, mode, None))
            file_bytes.append((rel, data))
    return members, file_bytes


def build_deb(directory: str, archive: str) -> None:
    control_path = os.path.join(directory, "DEBIAN", "control")
    if not os.path.isfile(control_path):
        die(f"missing {control_path}")
    control = read_control(control_path)
    members, files = walk_payload(directory)
    control_tar = tar_bytes(
        [
            ("./control", control.encode(), 0o644, None),
            ("./md5sums", md5sums(files).encode(), 0o644, None),
        ]
    )
    data_tar = tar_bytes(members)
    blob = b"!<arch>\n"
    blob += ar_member("debian-binary", b"2.0\n")
    blob += ar_member("control.tar.gz", gzip_bytes(control_tar))
    blob += ar_member("data.tar.gz", gzip_bytes(data_tar))
    with open(archive, "wb") as f:
        f.write(blob)
    print(f"dpkg-deb: built {archive}")


def find_davecc(explicit: str | None) -> str:
    if explicit:
        return explicit
    env = os.environ.get("DAVECC")
    if env:
        return env
    here = os.path.dirname(os.path.abspath(__file__))
    candidate = os.path.normpath(os.path.join(here, "..", "..", "c_compiler", "bin", "davecc"))
    if os.path.isfile(candidate) and os.access(candidate, os.X_OK):
        return candidate
    return "davecc"


def lib_dir(repo: str) -> str | None:
    env = os.environ.get("DAVECC_LIB_DIR")
    if env and os.path.isfile(os.path.join(env, "libcdaveos.so")):
        return env
    candidate = os.path.join(repo, "bazel-bin", "cc", "lib")
    if os.path.isfile(os.path.join(candidate, "libcdaveos.so")):
        return candidate
    return None


def compile_and_build(src: str, name: str, version: str, archive: str, davecc: str,
                      maintainer: str, description: str) -> None:
    here = os.path.dirname(os.path.abspath(__file__))
    repo = os.path.normpath(os.path.join(here, ".."))
    crt = os.path.join(repo, "user", "aarch64", "crt0.S")
    lds = os.path.join(repo, "user", "aarch64", "link_dyn.ld")
    if not os.path.isfile(crt) or not os.path.isfile(lds):
        die("cannot find crt0.S or link_dyn.ld")
    libs = lib_dir(repo)
    if libs is None:
        die("cannot find libcdaveos.so; set DAVECC_LIB_DIR (bazel build //cc:libcdaveos_so_copy)")
    stage = os.path.join(os.path.dirname(os.path.abspath(archive)) or ".", f".dpkg-deb-{name}")
    bindir = os.path.join(stage, "usr", "bin")
    debdir = os.path.join(stage, "DEBIAN")
    os.makedirs(bindir, exist_ok=True)
    os.makedirs(debdir, exist_ok=True)
    out_bin = os.path.join(bindir, name)
    cmd = [
        davecc,
        "-target",
        "aarch64-unknown-daveos-davecc",
        "-dynamic",
        "-fPIC",
        "-O2",
        "-Wl,-e",
        "-Wl,_start",
        "-Wl,-T",
        lds,
        crt,
        src,
        "-o",
        out_bin,
    ]
    print("dpkg-deb: " + " ".join(cmd))
    env = os.environ.copy()
    env["DAVECC_LIB_DIR"] = libs
    try:
        subprocess.check_call(cmd, env=env)
    except FileNotFoundError:
        die(f"davecc not found: {davecc}")
    except subprocess.CalledProcessError as exc:
        die(f"davecc failed ({exc.returncode})")
    os.chmod(out_bin, 0o755)
    control = (
        f"Package: {name}\n"
        f"Version: {version}\n"
        "Architecture: arm64\n"
        f"Maintainer: {maintainer}\n"
        f"Description: {description}\n"
    )
    with open(os.path.join(debdir, "control"), "w", encoding="utf-8") as f:
        f.write(control)
    build_deb(stage, archive)


def main() -> None:
    p = argparse.ArgumentParser(prog="dpkg-deb")
    p.add_argument("--build", nargs="+", metavar="ARG",
                   help="DIR [ARCHIVE]  pack a staged Debian tree")
    p.add_argument("--compile", metavar="FILE", help="compile one source with davecc and pack it")
    p.add_argument("--name", help="package and binary name for --compile")
    p.add_argument("--version", default="1.0")
    p.add_argument("--output", help="output .deb for --compile")
    p.add_argument("--davecc", help="path to the davecc binary")
    p.add_argument("--maintainer", default="DaveOS <daveos@localhost>")
    p.add_argument("--description", default="built with davecc")
    args = p.parse_args()
    if args.build:
        if len(args.build) == 1:
            directory = args.build[0]
            base = os.path.basename(os.path.abspath(directory.rstrip("/")))
            archive = base + ".deb"
        elif len(args.build) == 2:
            directory, archive = args.build
        else:
            die("--build takes DIR [ARCHIVE]")
        build_deb(directory, archive)
        return
    if args.compile:
        if not args.name or not args.output:
            die("--compile needs --name and --output")
        compile_and_build(
            args.compile,
            args.name,
            args.version,
            args.output,
            find_davecc(args.davecc),
            args.maintainer,
            args.description,
        )
        return
    p.print_help()
    sys.exit(2)


if __name__ == "__main__":
    main()
