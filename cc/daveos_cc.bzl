"""Helpers for DaveOS target cc_binary / cc_library with linker scripts."""

load("@rules_cc//cc:cc_binary.bzl", "cc_binary")
load("@rules_cc//cc:cc_library.bzl", "cc_library")

def daveos_cc_library(name, copts = [], features = [], **kwargs):
    # Freestanding DaveOS code is linked at fixed VAs (see supports_pic=False
    # on the DaveCC toolchain).
    cc_library(
        name = name,
        copts = copts,
        features = features,
        target_compatible_with = [
            "@platforms//cpu:aarch64",
            "//platforms:daveos",
        ],
        **kwargs
    )

def daveos_cc_binary(
        name,
        linker_script = None,
        linkopts = [],
        copts = [],
        deps = [],
        additional_linker_inputs = [],
        linkshared = False,
        features = [],
        out = None,
        **kwargs):
    """cc_binary for DaveOS with optional linker script and output rename.

    If |out| is set (e.g. "demo.ko", "vdso.so", "hello.elf"), a genrule copies
    the cc_binary product to that name so user_blobs / rootfs keep stable paths.
    """
    extra_linkopts = list(linkopts)
    extra_inputs = list(additional_linker_inputs)
    if linker_script != None:
        extra_linkopts = extra_linkopts + [
            "-Wl,-T",
            "$(location %s)" % linker_script,
        ]
        extra_inputs = extra_inputs + [linker_script]

    bin_name = name
    if out != None:
        bin_name = name + "_bin"

    # Shared objects need -fPIC; static ELFs / the kernel must not (toolchain
    # has supports_pic disabled so Bazel won't force .pic.o archives).
    extra_copts = list(copts)
    if linkshared and "-fPIC" not in extra_copts:
        extra_copts = extra_copts + ["-fPIC"]
    # cc_binary(linkshared=True) names the file lib<name>.so (and with out= we
    # use a _bin suffix). Stamp DT_SONAME as the public |out| basename so
    # DT_NEEDED consumers look up libplug.so rather than liblibplug_bin.so.
    if linkshared and out != None:
        extra_linkopts = extra_linkopts + ["-Wl,-soname," + out]

    cc_binary(
        name = bin_name,
        copts = extra_copts,
        linkopts = extra_linkopts,
        deps = deps,
        additional_linker_inputs = extra_inputs,
        linkshared = linkshared,
        features = features,
        target_compatible_with = [
            "@platforms//cpu:aarch64",
            "//platforms:daveos",
        ],
        **kwargs
    )

    if out != None:
        native.genrule(
            name = name,
            srcs = [":" + bin_name],
            outs = [out],
            cmd = "cp -f $(location :%s) $@" % bin_name,
            target_compatible_with = [
                "@platforms//cpu:aarch64",
                "//platforms:daveos",
            ],
        )
