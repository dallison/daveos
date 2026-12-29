#!/bin/sh
# QEMU with a cocoa window and ramfb. Boots with daveos.hdmi=1 so AdAstra
# loads hdmi.ko; davewm modesets to 2560x1920 and the window follows.
# virtio-sound plays through Core Audio, which is the HDMI session's sound.
# View → Zoom To Fit makes the window drag-resizable. USB tablet → event0.
#
# Prefers Apple HVF + GICv3 when available (see //:qemu_window). U-Boot+HVF
# still asserts in QEMU, so stay off that path.

# Never boot an old image if the rootfs build rejected a stale package cache.
set -e

# Force an arm64 Bazel. A plain launch from this shell gets a Bazel server whose
# actions run as x86_64 (Rosetta), which builds x86_64 host tools such as davecc.
BAZEL="arch -arm64 /opt/homebrew/bin/bazel"

$BAZEL build //toolchain:davecc_tools //:rootfs_img //:qemu_window
exec bazel-bin/qemu_window.sh
