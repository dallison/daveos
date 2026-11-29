"""DaveCC-only build rules for DaveOS (no clang/gcc)."""

load("@rules_cc//cc/common:cc_info.bzl", "CcInfo")

def _stdio_header(headers):
    for h in headers:
        if h.path.endswith("/stdio.h") or h.basename == "stdio.h":
            return h
    fail("davecc libc_headers missing stdio.h")

def _include_root_dirs(files):
    """Map marker files to -I roots (repo root or generated header dir)."""
    roots = {}
    for f in files:
        path = f.path
        if "/absl/" in path:
            roots[path.split("/absl/")[0]] = True
        elif "/phaser/" in path and not path.endswith("/phaser"):
            # external/phaser+/phaser/... → external/phaser+
            roots[path.split("/phaser/")[0]] = True
        elif "/toolbelt/" in path:
            roots[path.split("/toolbelt/")[0]] = True
        elif path.endswith("MODULE.bazel") or path.endswith("WORKSPACE"):
            roots[f.dirname] = True
        elif path.endswith(".phaser.h") or "/proto/" in path:
            # Generated headers: -I the bin dir that contains proto/.
            if "/proto/" in path:
                roots[path.split("/proto/")[0]] = True
            else:
                roots[f.dirname] = True
        else:
            roots[f.dirname] = True
    return sorted(roots.keys())

def _davecc_compile_impl(ctx):
    """Compile/link with @davecc//:davecc only."""
    davecc = ctx.executable.davecc
    out = ctx.outputs.out
    headers = ctx.files.headers
    inputs = list(ctx.files.srcs) + list(ctx.files.data)

    args = ctx.actions.args()
    args.add("-target", ctx.attr.target)
    if headers:
        stdio = _stdio_header(headers)
        args.add("-isystem", stdio.dirname)
        inputs = inputs + headers
    include_roots = ctx.files.include_roots
    if include_roots:
        inputs = inputs + list(include_roots)
        for root in _include_root_dirs(include_roots):
            args.add("-I%s" % root)
    for dep in ctx.attr.cc_deps:
        cc = dep[CcInfo]
        ctx_headers = cc.compilation_context.headers.to_list()
        inputs = inputs + ctx_headers
        for d in cc.compilation_context.quote_includes.to_list():
            args.add("-I%s" % d)
        for d in cc.compilation_context.includes.to_list():
            args.add("-I%s" % d)
        for d in cc.compilation_context.system_includes.to_list():
            args.add("-isystem%s" % d)
    args.add_all(ctx.attr.copts)
    if ctx.file.linker_script:
        args.add("-Wl,-T")
        args.add(ctx.file.linker_script)
        inputs = inputs + [ctx.file.linker_script]
    args.add_all(ctx.attr.linkopts)
    args.add_all([f.path for f in ctx.files.srcs])
    if ctx.file.libc:
        args.add(ctx.file.libc)
        inputs = inputs + [ctx.file.libc]
    args.add("-o", out)

    env = {}
    # -dynamic looks up libcdaveos.so + libcdaveos_crt.a via DAVECC_LIB_DIR.
    if ctx.file.daveos_lib_dir:
        lib_dir = ctx.file.daveos_lib_dir.dirname
        env["DAVECC_LIB_DIR"] = lib_dir
        inputs = inputs + [ctx.file.daveos_lib_dir]
        if ctx.file.daveos_lib_crt:
            inputs = inputs + [ctx.file.daveos_lib_crt]

    ctx.actions.run(
        executable = davecc,
        arguments = [args],
        inputs = depset(inputs),
        outputs = [out],
        mnemonic = "DaveCC",
        progress_message = "DaveCC %{label}",
        use_default_shell_env = True,
        env = env,
    )
    if ctx.attr.executable:
        return [DefaultInfo(files = depset([out]), executable = out)]
    return [DefaultInfo(files = depset([out]))]

davecc_compile = rule(
    implementation = _davecc_compile_impl,
    attrs = {
        "srcs": attr.label_list(allow_files = True, mandatory = True),
        "data": attr.label_list(allow_files = True),
        "out": attr.output(mandatory = True),
        "target": attr.string(mandatory = True),
        "copts": attr.string_list(),
        "linkopts": attr.string_list(),
        "linker_script": attr.label(allow_single_file = True),
        "libc": attr.label(allow_single_file = True),
        # Marker file under bazel-bin/libc (e.g. libcdaveos.so); its dirname
        # becomes DAVECC_LIB_DIR for -dynamic links.
        "daveos_lib_dir": attr.label(allow_single_file = True),
        "daveos_lib_crt": attr.label(allow_single_file = True),
        "headers": attr.label_list(allow_files = True),
        # Marker files whose containing include roots are passed as -I
        # (Abseil/Phaser/toolbelt repo roots, generated Phaser headers, …).
        "include_roots": attr.label_list(allow_files = True),
        # Host cc_library deps: headers + -I/-isystem from CcInfo (Abseil,
        # Phaser runtime, toolbelt, generated subspace_phaser, …).
        "cc_deps": attr.label_list(providers = [CcInfo]),
        "executable": attr.bool(default = False),
        "davecc": attr.label(
            default = Label("@davecc//:davecc"),
            executable = True,
            cfg = "exec",
        ),
    },
)

def _user_blobs_impl(ctx):
    out = ctx.outputs.out
    lines = ['  .section ".rodata.user_elf", "a"']
    for elf in ctx.files.elfs:
        base = elf.basename
        if base.endswith(".elf"):
            stem = base[:-4]
            sym = "user_%s_elf" % stem
        elif base.endswith(".so"):
            # libplug.so → user_libplug_so
            stem = base[:-3].replace("-", "_").replace(".", "_")
            sym = "user_%s_so" % stem
        elif base.endswith(".ko"):
            # demo.ko → user_demo_ko
            stem = base[:-3].replace("-", "_").replace(".", "_")
            sym = "user_%s_ko" % stem
        else:
            fail("expected .elf, .so, or .ko, got " + base)
        lines.append("  .global %s" % sym)
        lines.append("  .global %s_end" % sym)
        lines.append("  .p2align 3")
        lines.append("%s:" % sym)
        lines.append('  .incbin "%s"' % elf.path)
        lines.append("%s_end:" % sym)

    ctx.actions.write(output = out, content = "\n".join(lines) + "\n")
    return [DefaultInfo(files = depset([out]))]

user_blobs_asm = rule(
    implementation = _user_blobs_impl,
    attrs = {
        "elfs": attr.label_list(allow_files = True, mandatory = True),
        "out": attr.output(mandatory = True),
    },
)

def _elf_phys_load_impl(ctx):
    out = ctx.outputs.out
    script = ctx.file.script
    src = ctx.file.src
    ctx.actions.run_shell(
        inputs = [script, src],
        outputs = [out],
        command = "python3 \"%s\" \"%s\" \"%s\"" % (
            script.path,
            src.path,
            out.path,
        ),
        mnemonic = "ElfPhysLoad",
        progress_message = "Rewrite ELF load addrs %{label}",
        use_default_shell_env = True,
    )
    return [DefaultInfo(files = depset([out]))]

elf_phys_load = rule(
    implementation = _elf_phys_load_impl,
    attrs = {
        "src": attr.label(allow_single_file = True, mandatory = True),
        "out": attr.output(mandatory = True),
        "script": attr.label(
            default = Label("//tools:elf_phys_load_py"),
            allow_single_file = True,
        ),
    },
)
