#!/bin/sh

bazel build //toolchain:davecc_tools //:rootfs_img //:qemu_uboot_cmd
# optional but sure: rm -f /tmp/daveos_rootfs.img
exec bazel-bin/qemu_uboot_cmd.sh

