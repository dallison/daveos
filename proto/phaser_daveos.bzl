"""DaveCC-linked Phaser + Abseil subset for DaveOS subspace wire."""

# Runtime + generated message sources compiled with DaveCC (-fno-exceptions).
PHASER_DAVEOS_SRCS = [
    "@phaser//phaser/runtime:md5.cc",
    "@phaser//phaser/runtime:message.cc",
    "@phaser//phaser/runtime:phaser_bank.cc",
    "@cpp_toolbelt//toolbelt:payload_buffer.cc",
    "//proto:subspace_phaser_srcs",
]

# Abseil .cc files that DaveCC can compile for aarch64-daveos today.
# OS-dependent or still-broken TUs (str_format bind/parser, numbers, mutex,
# raw_logging, spinlock_wait, sysinfo, stacktrace) are covered by
# //kernel/subspace:absl_daveos_stubs.cc.
ABSL_DAVEOS_SRCS = [
    "@com_google_absl//absl/status:status.cc",
    "@com_google_absl//absl/status:status_payload_printer.cc",
    "@com_google_absl//absl/status:statusor.cc",
    "@com_google_absl//absl/status:internal/status_internal.cc",
    "@com_google_absl//absl/strings:string_view.cc",
    "@com_google_absl//absl/strings:str_cat.cc",
    "@com_google_absl//absl/strings:ascii.cc",
    "@com_google_absl//absl/strings:match.cc",
    "@com_google_absl//absl/strings:internal/memutil.cc",
    "@com_google_absl//absl/strings:internal/ostringstream.cc",
    "@com_google_absl//absl/strings:internal/utf8.cc",
    "@com_google_absl//absl/strings:internal/str_format/arg.cc",
    "@com_google_absl//absl/strings:internal/str_format/extension.cc",
    "@com_google_absl//absl/strings:internal/str_format/float_conversion.cc",
    "@com_google_absl//absl/strings:internal/str_format/output.cc",
    "@com_google_absl//absl/base:log_severity.cc",
    "@com_google_absl//absl/base:internal/throw_delegate.cc",
    "@com_google_absl//absl/base:internal/strerror.cc",
    "@com_google_absl//absl/base:internal/spinlock.cc",
    "@com_google_absl//absl/base:internal/cycleclock.cc",
    "@com_google_absl//absl/base:internal/unscaledcycleclock.cc",
    # thread_identity.cc / low_level_alloc.cc need sigset_t (not on DaveOS).
    "@com_google_absl//absl/base:internal/tracing.cc",
    "@com_google_absl//absl/container:internal/raw_hash_set.cc",
    "@com_google_absl//absl/container:internal/hashtablez_sampler.cc",
    "@com_google_absl//absl/container:internal/hashtablez_sampler_force_weak_definition.cc",
    "@com_google_absl//absl/hash:internal/hash.cc",
    "@com_google_absl//absl/hash:internal/city.cc",
    "@com_google_absl//absl/numeric:int128.cc",
    "@com_google_absl//absl/debugging:symbolize.cc",
    "@com_google_absl//absl/debugging:leak_check.cc",
    "@com_google_absl//absl/time:clock.cc",
    "@com_google_absl//absl/time:time.cc",
    # exponential_biased.cc is not visible from this package; stub if linked.
]

# Marker files: davecc_compile walks to the include root (repo root for
# absl/phaser/toolbelt; bin dir for generated proto headers).
PHASER_DAVEOS_INCLUDE_ROOTS = [
    "@com_google_absl//absl/status:status.h",
    "@phaser//phaser/runtime:message.h",
    "@cpp_toolbelt//toolbelt:payload_buffer.h",
    "//proto:subspace_phaser_hdrs",
]
