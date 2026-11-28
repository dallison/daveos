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

def _davecc_common_compile_flags(ctx, inputs):
    """Shared -target / -I / copts for per-file DaveCC compiles."""
    flags = ["-target", ctx.attr.target]
    headers = ctx.files.headers
    if headers:
        stdio = _stdio_header(headers)
        flags.extend(["-isystem", stdio.dirname])
        inputs.extend(headers)
    include_roots = ctx.files.include_roots
    if include_roots:
        inputs.extend(include_roots)
        for root in _include_root_dirs(include_roots):
            flags.append("-I%s" % root)
    for dep in ctx.attr.cc_deps:
        cc = dep[CcInfo]
        ctx_headers = cc.compilation_context.headers.to_list()
        inputs.extend(ctx_headers)
        for d in cc.compilation_context.quote_includes.to_list():
            flags.append("-I%s" % d)
        for d in cc.compilation_context.includes.to_list():
            flags.append("-I%s" % d)
        for d in cc.compilation_context.system_includes.to_list():
            flags.append("-isystem%s" % d)
    # Drop link-only flags from per-file compiles.
    for opt in ctx.attr.copts:
        if opt in ("-static", "-nostdlib", "-dynamic") or opt.startswith("-Wl,"):
            continue
        flags.append(opt)
    return flags

def _davecc_compile_impl(ctx):
    """Compile each source to .o then link with @davecc//:davecc.

    Per-file compiles keep DaveCC memory bounded when Phaser/Abseil are
    pulled into large targets (one mega-TU previously segfaulted).
    """
    davecc = ctx.executable.davecc
    out = ctx.outputs.out
    common_inputs = list(ctx.files.data)
    compile_flags = _davecc_common_compile_flags(ctx, common_inputs)

    objects = []
    passthrough = []
    for src in ctx.files.srcs:
        name = src.basename
        if not (name.endswith(".c") or name.endswith(".cc") or
                name.endswith(".cpp") or name.endswith(".S") or
                name.endswith(".s") or name.endswith(".asm")):
            # .so / .a / other inputs are linked as-is (legacy multi-src form).
            passthrough.append(src)
            continue
        obj = ctx.actions.declare_file(
            "%s.%s.o" % (out.basename, src.path.replace("/", "_").replace("..", "_")),
        )
        objects.append(obj)
        cargs = ctx.actions.args()
        cargs.add_all(compile_flags)
        cargs.add("-c")
        cargs.add(src)
        cargs.add("-o", obj)
        ctx.actions.run(
            executable = davecc,
            arguments = [cargs],
            inputs = depset(common_inputs + [src]),
            outputs = [obj],
            mnemonic = "DaveCCCompile",
            progress_message = "DaveCC compile %s (%s)" % (ctx.label, src.basename),
            use_default_shell_env = True,
        )

    link_inputs = list(objects) + list(passthrough) + list(ctx.files.data)
    largs = ctx.actions.args()
    largs.add("-target", ctx.attr.target)
    if ctx.files.headers:
        stdio = _stdio_header(ctx.files.headers)
        largs.add("-isystem", stdio.dirname)
        link_inputs.extend(ctx.files.headers)
    largs.add_all(ctx.attr.copts)
    if ctx.file.linker_script:
        largs.add("-Wl,-T")
        largs.add(ctx.file.linker_script)
        link_inputs.append(ctx.file.linker_script)
    largs.add_all(ctx.attr.linkopts)
    largs.add_all([o.path for o in objects])
    largs.add_all([f.path for f in passthrough])
    if ctx.file.libc:
        largs.add(ctx.file.libc)
        link_inputs.append(ctx.file.libc)
    largs.add("-o", out)

    env = {}
    if ctx.file.daveos_lib_dir:
        env["DAVECC_LIB_DIR"] = ctx.file.daveos_lib_dir.dirname
        link_inputs.append(ctx.file.daveos_lib_dir)
        if ctx.file.daveos_lib_crt:
            link_inputs.append(ctx.file.daveos_lib_crt)

    ctx.actions.run(
        executable = davecc,
        arguments = [largs],
        inputs = depset(link_inputs),
        outputs = [out],
        mnemonic = "DaveCCLink",
        progress_message = "DaveCC link %{label}",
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
