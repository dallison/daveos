"""CcToolchainConfigInfo for DaveCC targeting aarch64-unknown-daveos-davecc."""

load("@rules_cc//cc:action_names.bzl", "ACTION_NAMES")
load(
    "@rules_cc//cc:cc_toolchain_config_lib.bzl",
    "action_config",
    "feature",
    "flag_group",
    "flag_set",
    "tool",
    "tool_path",
    "variable_with_value",
)
load("@rules_cc//cc/common:cc_common.bzl", "cc_common")
load("@rules_cc//cc/toolchains:cc_toolchain_config_info.bzl", "CcToolchainConfigInfo")

_TARGET = "aarch64-unknown-daveos-davecc"

_ALL_COMPILE = [
    ACTION_NAMES.c_compile,
    ACTION_NAMES.cpp_compile,
    ACTION_NAMES.assemble,
    ACTION_NAMES.preprocess_assemble,
]

_ALL_CPP_COMPILE = [
    ACTION_NAMES.cpp_compile,
]

_ALL_LINK = [
    ACTION_NAMES.cpp_link_executable,
    ACTION_NAMES.cpp_link_dynamic_library,
    ACTION_NAMES.cpp_link_nodeps_dynamic_library,
]

def _stdio_include_dir(headers):
    for h in headers:
        if h.path.endswith("/stdio.h") or h.basename == "stdio.h":
            return h.dirname
    fail("libc headers missing stdio.h")

def _header_dir(headers, name):
    for h in headers:
        if h.basename == name:
            return h.dirname
    fail("missing header %s" % name)

def _impl(ctx):
    davecc = ctx.file.davecc
    archivist = ctx.file.archivist
    libc_inc = _stdio_include_dir(ctx.files.libc_headers)
    curses_inc = _header_dir(ctx.files.curses_headers, "curses.h")

    # Do not imply "pic" here: freestanding fixed-VA kernels fault if GOT
    # entries hold high VAs before the MMU is on. Targets opt in via
    # features = ["pic"] (see daveos_cc_binary linkshared=True).
    compile_implies = [
        "default_compile_flags",
        "user_compile_flags",
        "include_paths",
        "preprocessor_defines",
        "compiler_input_flags",
        "compiler_output_flags",
    ]

    link_implies = [
        "default_link_flags",
        "user_link_flags",
        "libraries_to_link",
        "output_execpath_flags",
        "linker_param_file",
    ]

    action_configs = [
        action_config(
            action_name = ACTION_NAMES.c_compile,
            tools = [tool(tool = davecc)],
            implies = compile_implies,
        ),
        action_config(
            action_name = ACTION_NAMES.cpp_compile,
            tools = [tool(tool = davecc)],
            implies = compile_implies,
        ),
        action_config(
            action_name = ACTION_NAMES.assemble,
            tools = [tool(tool = davecc)],
            implies = compile_implies,
        ),
        action_config(
            action_name = ACTION_NAMES.preprocess_assemble,
            tools = [tool(tool = davecc)],
            implies = compile_implies,
        ),
        action_config(
            action_name = ACTION_NAMES.cpp_link_executable,
            tools = [tool(tool = davecc)],
            implies = link_implies,
        ),
        action_config(
            action_name = ACTION_NAMES.cpp_link_dynamic_library,
            tools = [tool(tool = davecc)],
            implies = link_implies + ["shared_flag"],
        ),
        action_config(
            action_name = ACTION_NAMES.cpp_link_nodeps_dynamic_library,
            tools = [tool(tool = davecc)],
            implies = link_implies + ["shared_flag"],
        ),
        action_config(
            action_name = ACTION_NAMES.cpp_link_static_library,
            tools = [tool(tool = archivist)],
            implies = ["archiver_flags"],
        ),
        # DaveOS ELFs are used as-is; strip is a no-op copy.
        action_config(
            action_name = ACTION_NAMES.strip,
            tools = [tool(path = "/bin/cp")],
            flag_sets = [
                flag_set(
                    flag_groups = [
                        flag_group(flags = ["%{input_file}", "%{output_file}"]),
                    ],
                ),
            ],
        ),
    ]

    features = [
        # Disable Bazel's built-in clang/gcc legacy feature set.
        feature(name = "no_legacy_features"),
        # Off by default: Bazel would otherwise always emit .pic.o for
        # cc_library, and GOT-based high VAs break early boot (MMU off).
        # Shared objects pass -fPIC via daveos_cc_binary(linkshared=True).
        feature(name = "supports_pic", enabled = False),
        feature(name = "supports_dynamic_linker", enabled = True),
        # Prefer .a archives over --start-lib/--end-lib (daveld).
        feature(name = "supports_start_end_lib", enabled = False),
        feature(
            name = "default_compile_flags",
            enabled = True,
            flag_sets = [
                flag_set(
                    actions = _ALL_COMPILE,
                    flag_groups = [
                        flag_group(flags = [
                            "-target",
                            _TARGET,
                            "-nostdinc",
                            "-isystem",
                            libc_inc,
                            "-isystem",
                            curses_inc,
                        ]),
                    ],
                ),
                flag_set(
                    actions = _ALL_CPP_COMPILE,
                    flag_groups = [
                        flag_group(flags = [
                            "-std=c++26",
                            # Exceptions stay enabled at the toolchain level so
                            # AdAstra / toolbelt / co can build. Kernel and most
                            # /bin utilities pass -fno-exceptions in their copts.
                        ]),
                    ],
                ),
            ],
        ),
        feature(
            name = "default_link_flags",
            enabled = True,
            flag_sets = [
                flag_set(
                    actions = _ALL_LINK,
                    flag_groups = [
                        flag_group(flags = [
                            "-target",
                            _TARGET,
                        ]),
                    ],
                ),
            ],
        ),
        feature(
            name = "shared_flag",
            flag_sets = [
                flag_set(
                    actions = [
                        ACTION_NAMES.cpp_link_dynamic_library,
                        ACTION_NAMES.cpp_link_nodeps_dynamic_library,
                    ],
                    flag_groups = [flag_group(flags = ["-shared"])],
                ),
            ],
        ),
        feature(
            name = "user_compile_flags",
            enabled = True,
            flag_sets = [
                flag_set(
                    actions = _ALL_COMPILE,
                    flag_groups = [
                        flag_group(
                            flags = ["%{user_compile_flags}"],
                            iterate_over = "user_compile_flags",
                            expand_if_available = "user_compile_flags",
                        ),
                    ],
                ),
            ],
        ),
        feature(
            name = "user_link_flags",
            enabled = True,
            flag_sets = [
                flag_set(
                    actions = _ALL_LINK,
                    flag_groups = [
                        flag_group(
                            flags = ["%{user_link_flags}"],
                            iterate_over = "user_link_flags",
                            expand_if_available = "user_link_flags",
                        ),
                    ],
                ),
            ],
        ),
        feature(
            name = "include_paths",
            enabled = True,
            flag_sets = [
                flag_set(
                    actions = _ALL_COMPILE,
                    flag_groups = [
                        # DaveCC has no -iquote; map quote includes to -I.
                        flag_group(
                            flags = ["-I%{quote_include_paths}"],
                            iterate_over = "quote_include_paths",
                        ),
                        flag_group(
                            flags = ["-I%{include_paths}"],
                            iterate_over = "include_paths",
                        ),
                        flag_group(
                            flags = ["-isystem", "%{system_include_paths}"],
                            iterate_over = "system_include_paths",
                        ),
                    ],
                ),
            ],
        ),
        feature(
            name = "preprocessor_defines",
            enabled = True,
            flag_sets = [
                flag_set(
                    actions = _ALL_COMPILE,
                    flag_groups = [
                        flag_group(
                            flags = ["-D%{preprocessor_defines}"],
                            iterate_over = "preprocessor_defines",
                        ),
                    ],
                ),
            ],
        ),
        feature(
            name = "pic",
            flag_sets = [
                flag_set(
                    actions = _ALL_COMPILE,
                    flag_groups = [
                        flag_group(
                            flags = ["-fPIC"],
                            expand_if_available = "pic",
                        ),
                    ],
                ),
            ],
        ),
        feature(
            name = "compiler_input_flags",
            enabled = True,
            flag_sets = [
                flag_set(
                    actions = _ALL_COMPILE,
                    flag_groups = [
                        flag_group(
                            flags = ["-c", "%{source_file}"],
                            expand_if_available = "source_file",
                        ),
                    ],
                ),
            ],
        ),
        feature(
            name = "compiler_output_flags",
            enabled = True,
            flag_sets = [
                flag_set(
                    actions = _ALL_COMPILE,
                    flag_groups = [
                        flag_group(
                            flags = ["-o", "%{output_file}"],
                            expand_if_available = "output_file",
                        ),
                    ],
                ),
            ],
        ),
        feature(
            name = "output_execpath_flags",
            enabled = True,
            flag_sets = [
                flag_set(
                    actions = _ALL_LINK,
                    flag_groups = [
                        flag_group(
                            flags = ["-o", "%{output_execpath}"],
                            expand_if_available = "output_execpath",
                        ),
                    ],
                ),
            ],
        ),
        feature(
            name = "libraries_to_link",
            enabled = True,
            flag_sets = [
                flag_set(
                    actions = _ALL_LINK,
                    flag_groups = [
                        flag_group(
                            iterate_over = "libraries_to_link",
                            flag_groups = [
                                flag_group(
                                    flags = ["%{libraries_to_link.object_files}"],
                                    iterate_over = "libraries_to_link.object_files",
                                    expand_if_equal = variable_with_value(
                                        name = "libraries_to_link.type",
                                        value = "object_file_group",
                                    ),
                                ),
                                flag_group(
                                    flags = ["%{libraries_to_link.name}"],
                                    expand_if_equal = variable_with_value(
                                        name = "libraries_to_link.type",
                                        value = "object_file",
                                    ),
                                ),
                                flag_group(
                                    flags = ["%{libraries_to_link.name}"],
                                    expand_if_equal = variable_with_value(
                                        name = "libraries_to_link.type",
                                        value = "static_library",
                                    ),
                                ),
                                flag_group(
                                    flags = ["%{libraries_to_link.name}"],
                                    expand_if_equal = variable_with_value(
                                        name = "libraries_to_link.type",
                                        value = "interface_library",
                                    ),
                                ),
                                flag_group(
                                    flags = ["%{libraries_to_link.name}"],
                                    expand_if_equal = variable_with_value(
                                        name = "libraries_to_link.type",
                                        value = "dynamic_library",
                                    ),
                                ),
                                flag_group(
                                    flags = ["%{libraries_to_link.name}"],
                                    expand_if_equal = variable_with_value(
                                        name = "libraries_to_link.type",
                                        value = "versioned_dynamic_library",
                                    ),
                                ),
                            ],
                            expand_if_available = "libraries_to_link",
                        ),
                    ],
                ),
            ],
        ),
        feature(
            name = "linker_param_file",
            enabled = True,
            flag_sets = [
                flag_set(
                    actions = _ALL_LINK + [ACTION_NAMES.cpp_link_static_library],
                    flag_groups = [
                        flag_group(
                            flags = ["@%{linker_param_file}"],
                            expand_if_available = "linker_param_file",
                        ),
                    ],
                ),
            ],
        ),
        feature(
            name = "archiver_flags",
            enabled = True,
            flag_sets = [
                flag_set(
                    actions = [ACTION_NAMES.cpp_link_static_library],
                    flag_groups = [
                        flag_group(
                            flags = ["rc", "%{output_execpath}"],
                            expand_if_available = "output_execpath",
                        ),
                        flag_group(
                            iterate_over = "libraries_to_link",
                            flag_groups = [
                                flag_group(
                                    flags = ["%{libraries_to_link.name}"],
                                    expand_if_equal = variable_with_value(
                                        name = "libraries_to_link.type",
                                        value = "object_file",
                                    ),
                                ),
                                flag_group(
                                    flags = ["%{libraries_to_link.object_files}"],
                                    iterate_over = "libraries_to_link.object_files",
                                    expand_if_equal = variable_with_value(
                                        name = "libraries_to_link.type",
                                        value = "object_file_group",
                                    ),
                                ),
                            ],
                            expand_if_available = "libraries_to_link",
                        ),
                    ],
                ),
            ],
        ),
        feature(
            name = "dependency_file",
            enabled = True,
            flag_sets = [
                flag_set(
                    actions = _ALL_COMPILE,
                    flag_groups = [
                        flag_group(
                            flags = ["-MD", "-MF", "%{dependency_file}"],
                            expand_if_available = "dependency_file",
                        ),
                    ],
                ),
            ],
        ),
        feature(name = "opt"),
        feature(name = "dbg"),
        feature(name = "fastbuild"),
    ]

    # tool_paths still required by some Bazel code paths even with action_configs.
    # Prefer action_config tools=; these paths are unused for compile/link.
    tool_paths = [
        tool_path(name = "gcc", path = "/usr/bin/false"),
        tool_path(name = "cpp", path = "/usr/bin/false"),
        tool_path(name = "ar", path = "/usr/bin/false"),
        tool_path(name = "ld", path = "/usr/bin/false"),
        tool_path(name = "nm", path = "/usr/bin/true"),
        tool_path(name = "objdump", path = "/usr/bin/true"),
        tool_path(name = "strip", path = "/bin/cp"),
        tool_path(name = "gcov", path = "/usr/bin/true"),
    ]

    return [
        cc_common.create_cc_toolchain_config_info(
            ctx = ctx,
            features = features,
            action_configs = action_configs,
            artifact_name_patterns = [],
            cxx_builtin_include_directories = [libc_inc, curses_inc],
            toolchain_identifier = "davecc-aarch64-daveos",
            host_system_name = "local",
            target_system_name = "aarch64-unknown-daveos",
            target_cpu = "aarch64",
            target_libc = "daveos",
            compiler = "davecc",
            abi_version = "davecc",
            abi_libc_version = "daveos",
            tool_paths = tool_paths,
        ),
    ]

davecc_cc_toolchain_config = rule(
    implementation = _impl,
    attrs = {
        # Package-local copies (see //cc:davecc_bin). No cfg=exec: the genrule
        # already pulls the host binary via tools=, and the compile sandbox
        # must see the same target-config File the action_config references.
        "davecc": attr.label(
            mandatory = True,
            allow_single_file = True,
            executable = True,
            cfg = "target",
        ),
        "archivist": attr.label(
            mandatory = True,
            allow_single_file = True,
            executable = True,
            cfg = "target",
        ),
        "libc_headers": attr.label(
            mandatory = True,
            allow_files = True,
        ),
        "curses_headers": attr.label(
            mandatory = True,
            allow_files = True,
        ),
    },
    provides = [CcToolchainConfigInfo],
)
