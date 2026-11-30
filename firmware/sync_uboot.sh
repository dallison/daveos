#!/usr/bin/env bash
# Copy a freshly built QEMU aarch64 U-Boot into firmware/.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="${DAVEOS_UBOOT_BIN:-}"
if [[ -z "$SRC" ]]; then
  for c in \
    "$ROOT/../daveos-uboot/out/qemu-aarch64/u-boot.bin" \
    "$HOME/daveos-uboot/out/qemu-aarch64/u-boot.bin"; do
    if [[ -f "$c" ]]; then SRC="$c"; break; fi
  done
fi
if [[ -z "${SRC}" || ! -f "$SRC" ]]; then
  echo "error: set DAVEOS_UBOOT_BIN or build daveos-uboot first" >&2
  exit 1
fi
cp -f "$SRC" "$ROOT/firmware/u-boot-qemu-aarch64.bin"
INFO="$(dirname "$SRC")/build-info.txt"
if [[ -f "$INFO" ]]; then
  cp -f "$INFO" "$ROOT/firmware/u-boot-qemu-aarch64.build-info.txt"
fi
ls -la "$ROOT/firmware/u-boot-qemu-aarch64.bin"
