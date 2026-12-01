#!/bin/sh
# Direct-kernel QEMU boot. Prefers Apple HVF + GICv3 when available
# (see //:qemu_cmd); U-Boot+HVF still asserts in QEMU, so stay off that path.

bazel build //toolchain:davecc_tools //:rootfs_img //:qemu_cmd
# optional but sure: rm -f /tmp/daveos_rootfs.img
exec bazel-bin/qemu_cmd.sh
