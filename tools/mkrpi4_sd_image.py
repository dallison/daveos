#!/usr/bin/env python3
"""Build a dd-able Raspberry Pi 4 SD card image for DaveOS.

Layout (MBR):
  partition 1: FAT32 (~256 MiB) — Pi firmware, config.txt, u-boot.bin,
               DaveOS kernel.elf (unless --uboot-only)
  partition 2: ext4 — root filesystem (tiny stub when --uboot-only)

Firmware files are fetched from the raspberrypi/firmware GitHub tree unless
--firmware-dir is supplied.

With --uboot-only, the FAT partition gets an empty `uboot-only` marker so
U-Boot stops at its prompt (no DaveOS handoff). Use that to verify serial
before bringing up the kernel.
"""

from __future__ import annotations

import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

SECTOR = 512
FAT_PART_SECTORS = 256 * 1024 * 1024 // SECTOR  # 256 MiB
# Start FAT at 8192 sectors (4 MiB) for alignment.
FAT_START = 8192

# Core start4 stack + DT + UART overlay (PL011 on GPIO 14/15).
FIRMWARE_FILES = [
    "bootcode.bin",
    "start4.elf",
    "fixup4.dat",
    "fixup4cd.dat",
    "start4cd.elf",
    "bcm2711-rpi-4-b.dtb",
]

# Relative to boot/; copied into overlays/ on the FAT image.
FIRMWARE_OVERLAYS = [
    "overlays/disable-bt.dtbo",
]

CONFIG_TXT = """# DaveOS Raspberry Pi 4 boot
arm_64bit=1
enable_uart=1
# Free PL011 for GPIO 14/15 (otherwise it stays on Bluetooth).
dtoverlay=disable-bt
kernel=u-boot.bin
# Configure VideoCore legacy framebuffer for HDMI0/HDMI1.
# - core_freq_min=500 keeps HDMI1/HDMI0 pixel clocks alive when enable_uart=1.
# - max_framebuffers=2 lets start4.elf expose both HDMI0 and HDMI1 when attached.
# - hdmi_force_hotplug:0=1 drives HDMI0 even if HPD is late.
# - Do not force CEA 1080p. Forcing 1080p and later resizing the framebuffer
#   to the EDID size made the firmware scale (letterbox, blurry text, broken
#   thin lines). This ultrawide's EDID preferred mode is 3440x1440, but the
#   firmware was scanning 3840x2160 with totals 4458x2296, which is not the
#   CEA 4400x2250 297 MHz timing. CEA mode 95 is standard 3840x2160 30 Hz
#   so the HDMI sink gets a TV timing that carries audio. The framebuffer
#   stays 3840x2160 so pixels remain 1:1.
max_framebuffers=2
framebuffer_depth=32
gpu_mem=128
core_freq_min=500
disable_overscan=1
hdmi_enable_4kp60=1
hdmi_force_hotplug:0=1
hdmi_drive:0=2
hdmi_group:0=1
hdmi_mode:0=95
"""


def le16(n: int) -> bytes:
    return struct.pack("<H", n)


def le32(n: int) -> bytes:
    return struct.pack("<I", n)


def write_mbr(img: Path, fat_start: int, fat_sectors: int, ext_start: int,
              ext_sectors: int) -> None:
    mbr = bytearray(SECTOR)
    # Partition 1: FAT32 LBA
    p1 = 446
    mbr[p1 + 0] = 0x00
    mbr[p1 + 4] = 0x0c  # FAT32 LBA
    mbr[p1 + 8 : p1 + 12] = le32(fat_start)
    mbr[p1 + 12 : p1 + 16] = le32(fat_sectors)
    # Partition 2: Linux
    p2 = 462
    mbr[p2 + 0] = 0x00
    mbr[p2 + 4] = 0x83
    mbr[p2 + 8 : p2 + 12] = le32(ext_start)
    mbr[p2 + 12 : p2 + 16] = le32(ext_sectors)
    mbr[510] = 0x55
    mbr[511] = 0xaa
    with img.open("r+b") as f:
        f.write(mbr)


def fetch_firmware(dest: Path, base_url: str) -> None:
    dest.mkdir(parents=True, exist_ok=True)
    (dest / "overlays").mkdir(parents=True, exist_ok=True)
    for name in FIRMWARE_FILES + FIRMWARE_OVERLAYS:
        out = dest / name
        out.parent.mkdir(parents=True, exist_ok=True)
        if out.exists() and out.stat().st_size > 0:
            continue
        url = f"{base_url.rstrip('/')}/{name}"
        print(f"fetch {url}")
        last_err: Exception | None = None
        for attempt in range(4):
            try:
                urllib.request.urlretrieve(url, out)
                last_err = None
                break
            except Exception as e:
                last_err = e
                if out.exists():
                    out.unlink()
                if attempt + 1 < 4:
                    time.sleep(1.0 * (attempt + 1))
        if last_err is not None:
            raise RuntimeError(f"could not fetch {name}: {last_err}")


def which_mtools() -> tuple[str, str, str]:
    """Locate mformat/mcopy/mmd (Bazel sandbox PATH is sparse)."""
    candidates = [
        "/opt/homebrew/bin",
        "/usr/local/bin",
        "/usr/bin",
    ]
    path = os.environ.get("PATH", "")
    for d in candidates:
        if d not in path.split(":"):
            path = d + ":" + path
    os.environ["PATH"] = path
    mformat = shutil.which("mformat")
    mcopy = shutil.which("mcopy")
    mmd = shutil.which("mmd")
    if not mformat or not mcopy:
        raise RuntimeError(
            "need mtools (brew install mtools / apt install mtools)")
    if not mmd:
        raise RuntimeError("need mmd from mtools")
    return mformat, mcopy, mmd


def make_fat(fat_img: Path, size_bytes: int, files: dict[str, Path],
             config_txt: str, uboot_only: bool) -> None:
    """Create a FAT32 image and copy files with mtools (no root mount)."""
    mformat, mcopy, mmd = which_mtools()
    fat_img.write_bytes(b"\0" * size_bytes)
    # Format the zeroed image as FAT32 and treat it as drive ::
    subprocess.check_call(
        [mformat, "-F", "-v", "DAVEOSBOOT", "-i", str(fat_img), "::"],
        stdout=subprocess.DEVNULL,
    )
    tmp = Path(tempfile.mkdtemp(prefix="daveos-cfg-"))
    try:
        cfg = tmp / "config.txt"
        cfg.write_text(config_txt)
        # Create overlays/ before copying .dtbo files.
        if any(n.startswith("overlays/") for n in files):
            subprocess.check_call(
                [mmd, "-i", str(fat_img), "::overlays"],
                stdout=subprocess.DEVNULL,
            )
        for name, src in files.items():
            dest = f"::{name}"
            subprocess.check_call(
                [mcopy, "-o", "-i", str(fat_img), str(src), dest],
            )
        subprocess.check_call(
            [mcopy, "-o", "-i", str(fat_img), str(cfg), "::config.txt"],
        )
        if uboot_only:
            marker = tmp / "uboot-only"
            marker.write_text("stop at U-Boot prompt\n")
            subprocess.check_call(
                [mcopy, "-o", "-i", str(fat_img), str(marker), "::uboot-only"],
            )
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def make_stub_ext4(path: Path, size_mib: int = 8) -> None:
    """Minimal ext4 image so partition 2 exists (unused for uboot-only)."""
    path.write_bytes(b"\0" * (size_mib * 1024 * 1024))
    # Prefer mkfs.ext4; fall back to zeroed placeholder if unavailable.
    mkfs = shutil.which("mkfs.ext4")
    if mkfs:
        subprocess.check_call(
            [mkfs, "-F", "-L", "daveosroot", str(path)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("-o", "--output", required=True)
    ap.add_argument("--kernel", default="",
                    help="DaveOS kernel.elf (rpi4); omit with --uboot-only")
    ap.add_argument("--uboot", required=True, help="u-boot.bin for Pi 4")
    ap.add_argument("--rootfs", default="",
                    help="ext4 rootfs.img; omit with --uboot-only")
    ap.add_argument("--uboot-only", action="store_true",
                    help="Stop at U-Boot prompt (serial check; no DaveOS)")
    ap.add_argument("--firmware-dir", default="",
                    help="Directory with Pi firmware files (else download)")
    ap.add_argument(
        "--firmware-url",
        default="https://github.com/raspberrypi/firmware/raw/master/boot",
        help="Base URL for firmware files",
    )
    args = ap.parse_args()

    uboot = Path(args.uboot)
    out = Path(args.output)
    if not uboot.is_file():
        print(f"error: missing {uboot}", file=sys.stderr)
        return 1

    kernel: Path | None = None
    rootfs: Path | None = None
    if args.uboot_only:
        if args.kernel or args.rootfs:
            print("note: --uboot-only ignores --kernel/--rootfs",
                  file=sys.stderr)
    else:
        if not args.kernel or not args.rootfs:
            print("error: --kernel and --rootfs required "
                  "(or pass --uboot-only)", file=sys.stderr)
            return 1
        kernel = Path(args.kernel)
        rootfs = Path(args.rootfs)
        for p in (kernel, rootfs):
            if not p.is_file():
                print(f"error: missing {p}", file=sys.stderr)
                return 1

    work = Path(tempfile.mkdtemp(prefix="daveos-rpi4-img-"))
    try:
        fw_dir = Path(args.firmware_dir) if args.firmware_dir else work / "fw"
        if args.firmware_dir:
            if not fw_dir.is_dir():
                print(f"error: firmware-dir {fw_dir} missing", file=sys.stderr)
                return 1
        else:
            fetch_firmware(fw_dir, args.firmware_url)

        fat_bytes = FAT_PART_SECTORS * SECTOR
        fat_img = work / "boot.fat"
        files: dict[str, Path] = {"u-boot.bin": uboot}
        if kernel is not None:
            files["kernel.elf"] = kernel
        for name in FIRMWARE_FILES:
            src = fw_dir / name
            if src.is_file():
                files[name] = src
            else:
                print(f"warning: missing firmware {name}", file=sys.stderr)
        for rel in FIRMWARE_OVERLAYS:
            src = fw_dir / rel
            if src.is_file():
                files[rel] = src
            else:
                print(f"warning: missing firmware {rel}", file=sys.stderr)

        print("formatting FAT boot partition"
              + (" (U-Boot only)" if args.uboot_only else ""))
        make_fat(fat_img, fat_bytes, files, CONFIG_TXT, args.uboot_only)

        if rootfs is not None:
            root_path = rootfs
        else:
            root_path = work / "stub.ext4"
            print("creating stub ext4 for partition 2")
            make_stub_ext4(root_path)

        root_size = root_path.stat().st_size
        # Round root up to 1 MiB.
        root_sectors = (root_size + SECTOR - 1) // SECTOR
        ext_start = FAT_START + FAT_PART_SECTORS
        if root_sectors % 2048:
            root_sectors += 2048 - (root_sectors % 2048)
        total_sectors = ext_start + root_sectors
        total_bytes = total_sectors * SECTOR

        print(f"writing {out} ({total_bytes // (1024*1024)} MiB)")
        out.parent.mkdir(parents=True, exist_ok=True)
        with out.open("wb") as f:
            f.truncate(total_bytes)

        write_mbr(out, FAT_START, FAT_PART_SECTORS, ext_start, root_sectors)

        with out.open("r+b") as f:
            f.seek(FAT_START * SECTOR)
            f.write(fat_img.read_bytes())
            f.seek(ext_start * SECTOR)
            with root_path.open("rb") as rf:
                shutil.copyfileobj(rf, f, length=1024 * 1024)

        print(f"ok: {out}")
        if args.uboot_only:
            print("This image stops at the U-Boot prompt (uboot-only marker).")
        print("Flash (macOS):")
        print("  diskutil list")
        print("  diskutil unmountDisk /dev/diskN")
        print(f"  sudo dd if={out} of=/dev/rdiskN bs=4m status=progress")
        print("  diskutil eject /dev/diskN")
        print("Serial (GPIO 14/15, 3.3V, 115200): "
              "tio -b 115200 /dev/serial0")
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
