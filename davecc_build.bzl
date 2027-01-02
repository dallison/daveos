"""DaveOS build helpers that are not part of the DaveCC cc_toolchain."""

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
            # cc_binary outputs are extensionless (hello, ls, …).
            stem = base.replace("-", "_").replace(".", "_")
            sym = "user_%s_elf" % stem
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
    strip_script = ctx.file.strip_script
    src = ctx.file.src
    ctx.actions.run_shell(
        inputs = [script, strip_script, src],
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
        "strip_script": attr.label(
            default = Label("//tools:strip_elf_py"),
            allow_single_file = True,
        ),
    },
)

def _strip_elf_impl(ctx):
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
        mnemonic = "StripElf",
        progress_message = "Strip ELF %{label}",
        use_default_shell_env = True,
    )
    return [DefaultInfo(files = depset([out]))]

strip_elf = rule(
    implementation = _strip_elf_impl,
    attrs = {
        "src": attr.label(allow_single_file = True, mandatory = True),
        "out": attr.output(mandatory = True),
        "script": attr.label(
            default = Label("//tools:strip_elf_py"),
            allow_single_file = True,
        ),
    },
)
