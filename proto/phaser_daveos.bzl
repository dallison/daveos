"""DaveCC-linked Phaser + freestanding absl surface for DaveOS subspace wire."""

# Runtime + generated message sources compiled with DaveCC (-fno-exceptions).
PHASER_DAVEOS_SRCS = [
    "@phaser//phaser/runtime:md5.cc",
    "@phaser//phaser/runtime:message.cc",
    "@phaser//phaser/runtime:phaser_bank.cc",
    "@cpp_toolbelt//toolbelt:payload_buffer.cc",
    "//proto:subspace_phaser_srcs",
    "//proto:davewm_phaser_srcs",
]

# Marker files: davecc_compile walks to the include root (repo root for
# freestanding absl/phaser/toolbelt; bin dir for generated proto headers).
# Freestanding absl_fs replaces Google Abseil for DaveOS target builds.
PHASER_DAVEOS_INCLUDE_ROOTS = [
    "//kernel/subspace/absl_fs:absl/status/status.h",
    "@phaser//phaser/runtime:message.h",
    "@cpp_toolbelt//toolbelt:payload_buffer.h",
    "//proto:subspace_phaser_hdrs",
    "//proto:davewm_phaser_hdrs",
]
