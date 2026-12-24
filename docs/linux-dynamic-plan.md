# Plan: Running Prebuilt Dynamically Linked Linux AArch64 Binaries on DaveOS

## Goal

Run prebuilt dynamically linked AArch64 Linux executables (non-X11) directly on
DaveOS **without** shipping glibc or upstream Linux shared libraries in the
repo or rootfs. Instead:

- The kernel transparently redirects `/lib/ld-linux-aarch64.so.1` to
  `/lib/ld-daveos.so`.
- `/lib/ld-daveos.so` transparently redirects `libc.so.6`, `libm.so.6`,
  `libpthread.so.0`, `libdl.so.2`, and `librt.so.1` to DaveOS's own shared
  libraries (`libcdaveos.so`, `libm.so`, `libpthread.so`, `libdl.so`,
  `librt.so`), for both `DT_NEEDED` and `dlopen`.
- `libcdaveos.so` (in `~/c_compiler/libc/`) exports the glibc-ABI entry points
  and helper symbols that GCC/Clang-compiled Linux binaries expect.

---

## Current State (Verified)

### Already in place
- **Syscall ABI**: Native `svc #0` uses `x8` + Linux `__NR_*` numbers (~190
  handlers in `kernel/proc/syscall.cc`).
- **Static Linux ELF**: `user/aarch64/linux_static.S` (`ET_EXEC` at `0x400000`)
  already runs and passes in smoke.
- **`PT_INTERP` + auxv**: `kernel/proc/process.cc` (`load_with_interpreter`)
  loads the interpreter and builds a Linux auxv (`AT_PHDR`, `AT_BASE`,
  `AT_ENTRY`, `AT_RANDOM`, `AT_EXECFN`, `AT_SYSINFO_EHDR`, etc.).
- **vDSO**: `user/vdso/` already exports Linux AArch64 names
  (`__kernel_clock_gettime`, `__kernel_gettimeofday`, `__kernel_clock_getres`,
  `__kernel_getcpu`, `__kernel_rt_sigreturn`).
- **glibc entry shim**: `~/c_compiler/libc/glibc_start.c` already defines
  `__libc_start_main` in `libcdaveos.so`.
- **Matching / compatible struct layouts**:
  - `struct stat` (128 bytes, `st_size` at offset 48)
  - `struct termios` (60 bytes)
  - `jmp_buf` (fits in glibc's 312 bytes)
  - `pthread_mutex_t` (fits in 48), `pthread_cond_t` (fits in 48),
    `pthread_attr_t` (fits in 64), `pthread_rwlock_t` (fits in 56)

### Gaps to close
1. **Name redirection** (TODO 112 was marked done, but no alias exists yet in
   the kernel or loader).
2. **Struct ABI mismatches** (silent corruption risk — must be fixed):
   - `struct dirent` (`d_name` is not at glibc's offset 19)
   - `sigset_t` (not 128 bytes)
   - `struct sigaction` (`sa_flags` is not at offset 136)
   - `siginfo_t` (not 128 bytes)
3. **Missing `libcdaveos.so` symbols** (initial sample):
   - `__errno_location` (currently only `__davecc_errno_location`)
   - `__stack_chk_fail`, `__stack_chk_guard`
   - `__environ` (alias to `environ`)
   - `__printf_chk`, `__fprintf_chk`, `__memcpy_chk`, and other `_FORTIFY_SOURCE` wrappers
   - `__isoc99_sscanf`, `__isoc23_strtol`, etc.
   - `__ctype_b_loc`, `__ctype_tolower_loc`, `__ctype_toupper_loc`
   - `error`, `program_invocation_name`, `program_invocation_short_name`
4. **Missing `user/ld/ld-daveos.c` relocations**:
   - `R_AARCH64_COPY`
   - `DT_RELR` / `DT_RELRSZ` / `DT_RELRENT` (packed relative relocations used by modern toolchains)
   - `R_AARCH64_TLSDESC`
   - `R_AARCH64_IRELATIVE` / `STT_GNU_IFUNC`
   - Symbol versioning (`DT_VERSYM` / `DT_VERNEED`): currently ignored, which is fine initially.

---

## Step-by-Step Execution Plan

### Step 1 — Build Test Linux Binaries
Compile small AArch64 Linux dynamic test executables using stock `gcc` inside
an arm64 Linux container (e.g. Colima/Docker `debian:bookworm` or `ubuntu`)
and copy **only** the compiled test executables out (no `.so` files in the repo
or rootfs):
- `linux_hello_pie` (default `-fPIE -pie`)
- `linux_hello_nopie` (`-fno-PIE -no-pie`)
- Later: `linux_dirent_sig` (`opendir`/`readdir`, `sigaction`), `linux_threads` (`pthread_create`, `__thread` TLS).

Do **not** use DaveCC's `aarch64-unknown-linux-davecc` target for this test —
it links against `libdavecc.so.1`, not `libc.so.6`.

### Step 2 — Transparent Loader & SONAME Redirection
- **Kernel (`kernel/proc/process.cc`, `load_interpreter`)**:
  - When `interp` is `/lib/ld-linux-aarch64.so.1` (or `/lib64/ld-linux-aarch64.so.1`), load `/lib/ld-daveos.so` instead.
- **Userland loader (`user/ld/ld-daveos.c`)**:
  - In `load_needed` / `load_name` (and `rtld_open` for `dlopen`):
    - Treat `ld-linux-aarch64.so.1` as the loader itself (like `ld-daveos.so`).
    - Map SONAMEs via a small table:
      - `libc.so.6` → `libcdaveos.so`
      - `libm.so.6` → `libm.so`
      - `libpthread.so.0` → `libpthread.so`
      - `libdl.so.2` → `libdl.so`
      - `librt.so.1` → `librt.so`
- Optional: gate behind a `compat_linux` boolean in `daveos_config.bzl` so the
  `rtos` profile can omit it.

### Step 3 — Run `linux_hello_pie` and `linux_hello_nopie`
- **Loader (`user/ld/ld-daveos.c`)**:
  - Implement `R_AARCH64_COPY` (copy `st_size` bytes from defining DSO into main's BSS; ensure main's copy preempts the DSO symbol).
  - Implement `DT_RELR` / `DT_RELRSZ` / `DT_RELRENT` packed relative relocations.
- **libc (`~/c_compiler/libc/glibc_compat.c`, compiled into `libcdaveos.so`)**:
  - Add `__errno_location` (forwarding to `__davecc_errno_location`),
    `__environ` (alias to `environ`), `__stack_chk_guard`, `__stack_chk_fail`,
    and any other undefined symbols reported by `ld-daveos` when launching
    `linux_hello_pie` / `linux_hello_nopie`.
- **Done when**: Both PIE and non-PIE GCC-built Linux binaries print and exit
  with the expected status on QEMU.

### Step 4 — Align the Four Mismatched Struct Layouts
Update `~/c_compiler/libc/include/` (and matching kernel ABI headers in
`kernel/`) to match Linux AArch64 glibc layouts, guarded by `static_assert`s:
1. `struct dirent` (`d_name` at offset 19: `d_ino`, `d_off`, `d_reclen`, `d_type`, `d_name`)
2. `sigset_t` (128 bytes)
3. `struct sigaction` (`sa_flags` at offset 136)
4. `siginfo_t` (128 bytes)

This requires updating `kernel/proc/signal.h`, `kernel/proc/process.cc`, and
rebuilding userland, but avoids maintaining a second parallel ABI.
- **Done when**: A GCC-built Linux test calling `opendir`/`readdir` and
  installing/catching a signal with `sigaction` passes on QEMU.

### Step 5 — Broaden glibc ABI & Loader Support
- Add `_FORTIFY_SOURCE` wrappers (`__printf_chk`, `__fprintf_chk`,
  `__snprintf_chk`, `__memcpy_chk`, `__memmove_chk`, `__memset_chk`,
  `__strcpy_chk`, etc.).
- Add `__ctype_b_loc`, `__ctype_tolower_loc`, `__ctype_toupper_loc`.
- Add `__isoc99_*` / `__isoc23_*` aliases (`sscanf`, `strtol`, `strtoul`, etc.).
- Add `error`, `program_invocation_name`, `program_invocation_short_name`.
- Add `R_AARCH64_TLSDESC` and `R_AARCH64_IRELATIVE` / `STT_GNU_IFUNC` in
  `user/ld/ld-daveos.c`.
- **Done when**: A GCC-built Linux multi-threaded test (`pthread_create` +
  `__thread` TLS + `printf`) passes on QEMU.

### Step 6 — Run a Real Prebuilt Linux Utility
- Write a small host script (`tools/check_linux_imports.py`) that runs
  `llvm-nm -D --undefined-only` on a target Linux ELF and diffs against
  `libcdaveos.so` / `libm.so` / `libpthread.so` / `libdl.so` / `librt.so`
  exports.
- Pick a real prebuilt Debian/Ubuntu arm64 C utility with minimal missing
  imports (e.g. `busybox`, `jq`, `file`, or `curl`), fill any remaining libc
  stubs/syscalls surfaced by `strace`, and verify it runs on DaveOS.
- C++ binaries are a later phase (they additionally require `libstdc++.so.6`
  and `libgcc_s.so.1`).
- **Done when**: Debian coreutils `cat` runs on QEMU.

A Linux-built library such as `libjq.so.1` can be loaded intact. It does not
need a DaveOS rewrite. `ld-daveos` already maps its `libc.so.6` / `libm.so.6`
dependencies onto DaveOS libraries. Extra `DT_NEEDED` names such as
`libonig.so.5` must be present on the rootfs, and every undefined symbol in
those objects must resolve.

### Step 7 — Fill remaining common glibc symbols
glibc exports thousands of names DaveOS does not. Most are unused internals.
The useful set is what Debian C utilities actually import. A sample of 92
arm64 binaries (`bash`, coreutils, `grep`, `sed`, `find`, `tar`, util-linux,
procps, `jq`) found 14 already fully resolved, 56 blocked only by missing
glibc symbols, and 22 that also need other libraries (SELinux, ACL,
`libmount`, GMP, PCRE2, `libonig`).

- **Easy aliases and wrappers** in `~/c_compiler/libc/glibc_compat.c` and
  `libm` (done):
  - unlocked stdio: `fwrite_unlocked`, `fread_unlocked`, `fflush_unlocked`,
    `clearerr_unlocked`, `__uflow`
  - fortify leftovers: `__vsnprintf_chk`, `__vasprintf_chk`, `__asprintf_chk`,
    `__open_2`, `__openat_2`, `__stpcpy_chk`, `__explicit_bzero_chk`,
    `__fdelt_chk`, `__strncat_chk`, `__realpath_chk`, `__fread_unlocked_chk`,
    `__vsyslog_chk`, `__longjmp_chk`
  - string helpers: `rawmemchr`, `memrchr`, `memmem`, `strchrnul`, `stpncpy`
  - BSD diagnostics: `err`, `errx`, `warn`, `warnx`, `error_at_line`
  - existing functions under glibc names: `__getdelim`, `_setjmp`, `creat`,
    `getdtablesize`, `secure_getenv`, `setlinebuf`
  - `asprintf` / `vasprintf`, `arc4random*`, leftover gettext names
    (`dcngettext`, `dngettext`, `ngettext`, `__dcgettext`)
  - math aliases: `drem`, `gamma`, `scalb`, `significand`, `exp10`, `lgamma_r`
- **Real libc implementations**: `fnmatch`, `wcwidth` / `wcswidth`,
  `btowc` / `wctob`, `rpmatch`, `mkostemp`, `canonicalize_file_name`,
  Bessel `j0` / `j1` / `jn` / `y0` / `y1` / `yn`, and `statx` / `fallocate`
  wrappers. The kernel already has `statx` and `fallocate`.
- **Larger jobs**: GNU regex (`re_compile_pattern` and friends), locale `_l`
  variants such as `strtod_l`, `iconv` / `gconv`, `argp`, `obstack`.
  `renameat2`, `pselect`, and `splice` also need kernel syscall support.
  POSIX `regex_t` / `regmatch_t` now match the glibc aarch64 layout
  (`regex_t` 64 bytes, `regoff_t` 32-bit) so prebuilt Linux binaries can
  call `regcomp` / `regexec`.
- **Leftover sample symbols** in `~/c_compiler/libc/glibc_leftover.c`:
  `sigsetmask`, `lutimes` / `futimesat`, `mkstemps`, `__fpurge`,
  `dprintf` / `__dprintf_chk`, `jrand48`, `__tzname` / `__timezone` /
  `__daylight`, `nftw`, utmpx/tty leftovers, `scandirat`, `tcgetsid`,
  NSS/`getent` names, SysV `msg*` / `sem*`, `fopencookie`, and
  `capget` / `capset` / `unshare` / `vhangup` / `signalfd` wrappers.
  The kernel handles `signalfd4`, `vhangup`, `unshare`, and `TIOCGSID`.
- **Done when**: the easy symbols and the real implementations above are
  exported, and `tools/check_linux_imports.py` reports them present for
  `libjq` and the sampled utilities that only lacked those names.
