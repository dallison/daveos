"""DaveCC-linked Phaser + freestanding absl surface for DaveOS subspace wire."""

load("//:daveos_config.bzl", "cfg")

# Runtime + generated message sources compiled with DaveCC (-fno-exceptions).
# Columnar plugins (Arrow/Avro/Parquet) are stubbed via proto/phaser_fs — they
# must not be linked into the freestanding kernel/userspace image.
PHASER_DAVEOS_SRCS = [
    "@phaser//phaser/runtime:message.cc",
    "@phaser//phaser/runtime:message_property.cc",
    "@phaser//phaser/runtime:payload_buffer.cc",
    "@phaser//phaser/runtime:phaser_bank.cc",
    "//proto:subspace_phaser_srcs",
    "//proto:subspace_telemetry_phaser_srcs",
    "//proto:davewm_phaser_srcs",
] + (["//proto:service_phaser_srcs"] if cfg("kernel_services") else [])

# Marker files: davecc_compile walks to the include root (repo root for
# freestanding absl/phaser/toolbelt; bin dir for generated proto headers).
# Freestanding absl_fs replaces Google Abseil for DaveOS target builds.
PHASER_DAVEOS_INCLUDE_ROOTS = [
    "//kernel/subspace/absl_fs:absl/status/status.h",
    "@phaser//phaser/runtime:message.h",
    "@cpp_toolbelt//toolbelt:hexdump.h",
    "//proto:subspace_phaser_hdrs",
    "//proto:subspace_telemetry_phaser_hdrs",
    "//proto:davewm_phaser_hdrs",
    "//proto:service_phaser_hdrs",
]
