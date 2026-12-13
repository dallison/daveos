# Auxiliary vector

The auxiliary vector (auxv) is the Linux-style list of key/value pairs the
kernel writes on a new process's initial user stack, immediately after
`envp`. `ld-daveos.so` and `getauxval` walk it to find the executable's
program headers, the interpreter's load address, the real entry point, and
the vDSO.

It is built by `write_exec_stack` in `kernel/proc/process.cc`. The key constants
live in `kernel/proc/auxv.h`.

## Where it sits

The vector is not at a fixed address. It is part of the initial stack
image, which is packed against the top of the user stack and grows
downward.

| Symbol | Address |
| --- | --- |
| `USER_STACK_TOP` | `1<<48` / TASK_SIZE (exclusive; strings are packed up against this) |
| `USER_STACK_LIMIT` | `USER_STACK_TOP − 8 MiB` (access at or below this is fatal) |

The initial stack pointer is `USER_STACK_TOP` minus the size of the whole
block, and it points at `argc`. From there, addresses increase:

```
argc                         <- SP
argv[0 .. argc-1]
NULL
envp[0 .. ]
NULL
auxv: (key, value) pairs, 16 bytes each, ending in (AT_NULL, 0)
[alignment padding]
AT_RANDOM (16 bytes), AT_EXECFN path, env strings, argv strings
                                                 <- packed up against USER_STACK_TOP
```

The auxv therefore starts at:

```
SP + 8 * (argc + 1 + envc + 1)
```

`AT_RANDOM` and `AT_EXECFN` are pointers back into that string blob at the
top of the stack. Strings are copied from `USER_STACK_TOP` downward: argv
strings first (so `argv[0]` is the highest), then env strings, then the
exec path, then the 16 random bytes. Alignment slack sits between the
`AT_NULL` pair and the lowest string byte. Both the string region and the
whole block are rounded up to 16 bytes.

`user/ld/aarch64/ld_start.S` starts from the stack pointer the kernel left,
skips `argc`, `argv`, and `envp`, and reads `AT_BASE`, `AT_ENTRY`,
`AT_PHDR`, and `AT_PHNUM` out of the vector before calling `ld_main`.

## The pairs

A normal exec gets the full vector: a static ELF through
`populate_static_auxv`, or a `PT_INTERP` binary through
`load_with_interpreter`. That is 18 pairs, in this order:

| Key | Value |
| --- | --- |
| `AT_PHDR` (3) | `0x88002000` |
| `AT_PHENT` (4) | `sizeof(Elf64_Phdr)` |
| `AT_PHNUM` (5) | program-header count |
| `AT_PAGESZ` (6) | `PAGE_SIZE` (4096) |
| `AT_BASE` (7) | interpreter load address (`0x90000000` for the fixed `ld-daveos.so`; `0` for a static ELF) |
| `AT_FLAGS` (8) | 0 |
| `AT_ENTRY` (9) | the main ELF's `e_entry` |
| `AT_UID` (11) | real uid |
| `AT_EUID` (12) | effective uid |
| `AT_GID` (13) | real gid |
| `AT_EGID` (14) | effective gid |
| `AT_HWCAP` (16) | 0 |
| `AT_CLKTCK` (17) | 100 |
| `AT_SECURE` (23) | 1 when uid/gid differ from euid/egid, otherwise 0 |
| `AT_RANDOM` (25) | pointer to 16 random bytes in the stack string area |
| `AT_EXECFN` (31) | pointer to the exec path string in the stack string area |
| `AT_SYSINFO_EHDR` (33) | `0x88004000`, the vDSO ELF |
| `AT_NULL` (0) | 0 |

When the full vector is not published, the kernel still writes a short one
so `getauxval` can find the vDSO: `AT_PAGESZ`, `AT_SYSINFO_EHDR`, `AT_NULL`.

## `AT_PHDR` is a separate page

`AT_PHDR` does not point into the ELF image. The kernel copies the
executable's `Elf64_Phdr` array into its own page and points the auxv entry
there. The copy must fit in one page; a larger header table is left out and
the full vector is not published.

That page is `USER_AUX_PHDR_BASE` (`0x88002000`), mapped read-write for the
copy-out. It sits with the other fixed helper pages, above the ELF window
(`USER_ELF_END` is `0x88000000`):

| Page | Address |
| --- | --- |
| sigtramp (`USER_SIGTRAMP_BASE`) | `0x88000000` |
| thread trampoline (`USER_THREAD_TRAMP_BASE`) | `0x88001000` |
| auxv program headers (`USER_AUX_PHDR_BASE`) | `0x88002000` |
| vvar (`USER_VVAR_BASE`) | `0x88003000` |
| vDSO (`USER_VDSO_BASE`, `AT_SYSINFO_EHDR`) | `0x88004000` |

`AT_BASE` is the interpreter's load address so userland ld can size its DSO
window from the interpreter's own program headers. The fixed-address
`ld-daveos.so` is linked at `USER_DSO_BASE` (`0x90000000`) with a load bias
of 0; the kernel still reports `0x90000000` in that case. A static ELF
reports `0`. `AT_ENTRY` is always the main executable's `e_entry`, which is
where ld jumps after it finishes.
