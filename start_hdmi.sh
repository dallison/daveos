#!/bin/sh
# Direct-kernel QEMU boot. Prefers Apple HVF + GICv3 when available
# (see //:qemu_cmd); U-Boot+HVF still asserts in QEMU, so stay off that path.

# Force an arm64 Bazel. A plain launch from this shell gets a Bazel server whose
# actions run as x86_64 (Rosetta), which builds x86_64 host tools such as davecc.
BAZEL="arch -arm64 /opt/homebrew/bin/bazel"

$BAZEL build //toolchain:davecc_tools //:rootfs_img //:qemu_cmd
# optional but sure: rm -f /tmp/daveos_rootfs.img
bazel build //:qemu_window && exec bazel-bin/qemu_window.sh
