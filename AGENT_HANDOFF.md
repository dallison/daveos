# Agent handoff — DaveOS userland FS utils

**Date:** 2026-11-29  
**Workspace:** `~/daveos` (DaveCC at `~/c_compiler` via Bazel `local_path_override`)

## Goal of recent work

Add common Unix filesystem utilities in **C++26**, wired into `user/bin/BUILD.bazel` + rootfs user image, with usual CLI flags. Smoke-tested under QEMU (login `dallison`, empty password; `sudo` for root-only ops).

## Done (this stretch)

| Utility | Path | Notes |
|---------|------|--------|
| `ln` | `user/bin/ln.cc` | Prior work; hardlink/symlink |
| `ls` | `user/bin/ls.cc` | `-aAdFhlRrStC1`, `--color[=auto\|always\|never]` / `-G`; Linux-like colors; `-h` = human sizes (not help — use `--help`) |
| `mkdir` | `user/bin/mkdir.cc` | `-pv`, `-m mode` |
| `rmdir` | `user/bin/rmdir.cc` | `-pv` |
| `rm` | `user/bin/rm.cc` | `-firRdv` |
| `cp` | `user/bin/cp.cc` | `-finprva` |
| `mv` | `user/bin/mv.cc` | `-finv`; dir move = copy+rm fallback |
| `chmod` | `user/bin/chmod.cc` | `-Rcfhv`; octal + symbolic modes |
| `chown` | `user/bin/chown.cc` | `-Rcfhv`; `owner[:group]` / `:group`; needs root |

Shared helpers: `user/bin/fs_util.h` (header-only; bins that need it list it in BUILD and use `-Iuser/bin`).

Also earlier in the longer arc (still relevant): DaveCC as real Bazel `cc_toolchain` (`//platforms:daveos_aarch64`, `//cc`), mkext4 extent-root-full fix, `ls -l` uid/gid via `DaveWireStatus`.

## Kernel / libc changes for chown

- **Syscall:** `DAVEOS_SYS_CHOWN` (= 264) in both:
  - `kernel/abi/daveos_syscalls.h`
  - `~/c_compiler/libc/include/davecc_daveos_syscalls.h`
- **Kernel:** `Filesystem::set_owner` (default Inval); `Ext4Fs::set_owner`; `Vfs`/`Vnode`/`FdTable` wiring; `sys_chown` (euid 0 required); uid/gid `0xffffffff` = leave unchanged.
- **Libc (`~/c_compiler`):** `chown` / `lchown` implemented for DaveOS; `chmod` now follows symlinks (follow=1); added `lchmod` for `chmod -h`.

Keep daveos + c_compiler syscall header numbers in sync when adding DaveOS-only syscalls.

## Hard rules (workspace)

1. **DaveCC bugs → fix in `~/c_compiler`, never dodge in DaveOS** (see `.cursor/rules/davecc-bugs.mdc`).
2. **QEMU boot wait ≤ 10s** unless the test itself needs longer (see `.cursor/rules/kernel-boot-wait.mdc`).
3. Prefer `bazel build //:kernel` / `//:rootfs_img` / `//:qemu_cmd`; `make` is a thin PATH-based alternative.

## Known gaps / gotchas

- **davefs cannot rename directories** (`Vfs::rename` returns Inval). `mv` falls back to recursive copy + delete. File rename on same FS works (hardlink+unlink on davefs/ext4).
- **`kstatus_to_errno` collapses most errors to `-1`** → userspace often sees `EPERM` (errno 1). Commands that need fine errno (e.g. EXDEV vs ENOENT) should `lstat` first where it matters (`mv` already does).
- **No `/bin/touch` or `/bin/sleep`** yet — tests create files with `echo … > file`.
- **New files often show owner `root`** (ext4 create does not yet stamp creator euid/egid). `chown` via `sudo` works on ext4.
- **davefs has no uid/gid inode fields** — `set_owner` unsupported there (Inval); rootfs in QEMU is **ext4**.
- **`mkdir -p -v`** previously printed truncated paths due to embedded NUL in `std::string` + println; fixed via `substr` parents.
- Interactive shell echoes with ANSI/line-edit redraws — QEMU automation should wait for a **line-anchored** sentinel (`\n__M1__\n`), not a marker that appears while typing.

## Build / test pattern

```bash
bazel build //user/bin:chmod //user/bin:chown //:kernel //:rootfs_img
# Merge fresh image, run qemu-system-aarch64 with virtconsole stdio
# Login: dallison (empty password)
# Root ops: sudo chown …
```

Bins are listed in the `daveos_cc_binary` listcomp and in `filegroup(name = "elfs")` in `user/bin/BUILD.bazel`.

## Suggested next work

Pick from userland completeness / `TODO.md`, for example:

1. `touch`, `sleep`, `head`/`tail`/`wc`, `chmod`/`chown` polish if needed
2. Kernel: **directory rename** on davefs/ext4 (so `mv` need not copy)
3. Stamp **creator uid/gid** on ext4 `create_*`
4. Richer `kstatus_to_errno` mapping (NotFound→ENOENT, Exist→EEXIST, …)
5. Continue Safe-RTOS / VM / net items already tracked in `TODO.md`

## Files to open first in a new agent

- `user/bin/{ls,mkdir,rm,cp,mv,chmod,chown}.cc`, `user/bin/fs_util.h`, `user/bin/BUILD.bazel`
- `kernel/fs/vfs.cc` (rename / set_owner), `kernel/fs/ext4.cc` (set_owner)
- `~/c_compiler/libc/posix_fs.c`, `posix_ipc.c`, `include/davecc_daveos_syscalls.h`
- `.cursor/rules/davecc-bugs.mdc`, `kernel-boot-wait.mdc`
- `TODO.md` for broader backlog

## Do not

- Commit unless the user asks
- Workaround DaveCC bugs inside DaveOS
- Leave QEMU running past a failed 10s boot wait
