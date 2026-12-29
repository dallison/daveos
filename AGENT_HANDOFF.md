# Agent handoff — TODO 332 Chromium on DaveOS

**Date:** 2026-12-29
**Workspace:** `~/daveos` (`https://github.com/dallison/daveos.git`, branch `main`)  
**Compiler/libc/linker:** `~/c_compiler` (`https://github.com/dallison/c_compiler.git`, branch `master`)  
DaveOS pulls DaveCC with `local_path_override` from `../c_compiler`.

This is work in progress. Another machine needs **both** repos at the commits
that contain this file. The Chromium tree is not in git.

Sandbox plan (do not edit):
`~/.cursor/plans/chromium_sandbox_on_daveos_5e6b05b8.plan.md`

TODO 332: run the existing Raspberry Pi / Debian arm64 Chromium. Do not build
Chromium. Do not mark TODO 332 done until Chromium actually runs.

## Goal

HDMI QEMU shows a Chromium window, a local page or `https://example.com`
paints, and mouse/keyboard can focus and scroll.

First launch: log in on the HDMI desktop as **dallison** (UID 1000), then run:

```text
chromium file:///usr/share/chromium/daveos.html
```

Both `/bin/chromium` and `/usr/bin/chromium` use the packaged launcher.
It rejects root, defaults to X11 `:0` and the user's session bus, and uses
`$HOME/.config/chromium` with a private umask. It selects software rendering
but does not disable the sandbox, zygote or multiprocess mode. The unchanged
ELF is `/usr/lib/chromium/chromium`. Rebuild the whole image, including the
loader and libc; replacing only the kernel is not sufficient.

**Sandboxed multiprocess QEMU milestone reached. Pi 4 hardware test pending.**

## Latest verification and next step

- The direct Debian ELF painted the local document, accepted pointer focus
  and keyboard input, opened a new tab, closed with exit status 0 and
  repainted on restart with the same profile. Use normal QEMU networking.
  Click the omnibox and **type** `chrome://sandbox` (the command-line URL
  opened a new-tab page instead). Chromium reported Namespace, PID and
  network namespaces, seccomp-BPF and TSYNC active. Yama ptrace protection
  was **not** present. This is a compatibility check, not a security audit.
- Leave the local page open for at least 130 seconds **after launch**.
  The old libc's `realpath()` issued private syscall `0x1015` around the
  two-minute mark. Chromium's SIGSYS handler deliberately faulted and the
  browser replaced the GPU process, so a surviving window alone is not a
  pass. Reproduced in QEMU; with `readlinkat`-based resolution the original
  GPU PID still had `Seccomp: 2` after 130 seconds and the omnibox opened
  `chrome://sandbox`. `seccomp_demo` checks resolution with `0x1015` denied.
- From the serial root console check `ps -ef` and `/proc/PID/status` for
  zygote children, not the unsandboxed browser process. Observed separate
  processes with nested `NSpid` ending in 1, UID map `1000 1000 1`,
  `CapEff: 0`, `NoNewPrivs: 1`, `Seccomp: 2`, `Seccomp_filters: 1`.
  Compare `readlink /proc/PID/ns/pid`, `ns/net` and `ns/user` with the
  browser. Forked children can retain the zygote cmdline in DaveOS procfs.
- The 15-second disconnect came from closing a forked descriptor removing
  its parent's epoll watch. Watches now follow the open file description.
  On process exit, blocked poll/select/epoll workers resume to unsubscribe
  and drop file references before their stacks are reclaimed. Previously
  a socket peer could miss EOF even after waitpid; `zygote_demo` verifies
  EOF for both poll and epoll.
  Proc maps skip sparse V8 holes. Zygote isolation needs shared-FS vfork
  and descriptor-aware `/proc/self/fd` stat after chroot. Linux ELF
  pthreads now use clone, loader-supplied initial TLS, clear-tid futexes
  and Linux syscalls. Chromium's filters trapped the old private thread
  and fstat calls; no private-syscall exception was added to seccomp.
- Check `ls -ld /home/dallison/.config/chromium` after the first launch.
  The profile should be `drwx------` owned by `dallison:dallison`.
  New ext4 inodes now record the creator's effective IDs; the non-root
  namespace regression checks ownership and directory access by a second UID.
- The packaged launcher refused root and painted the local page as
  `dallison`. After closing and immediately relaunching with the same
  profile, both browser exits were 0 and `ps -ef` showed no Chromium,
  renderer or Crashpad processes. `/proc/self/fd` now uses the next fd
  number as its cursor; counting open files skipped adjacent descriptors
  while Crashpad was closing them. Normal Unix socket peer shutdown no
  longer reports the backing pipe's `POLLERR`.
- `kernel_bpf` is required by `pkg_chromium`, independent of Landlock.
  The kernel validates classic seccomp filters and translates them once
  for DaveCC's shared eBPF interpreter core. This is not general `bpf()`
  program loading. See `tools/test_bpf_filter.cc` and the sibling Bazel
  targets `//:bpf_core_test` and `//:bpf_runtime_smoke_test`.
- Run `python3 tools/test_chromium_abi.py`, `python3 tools/test_dbus.py`
  and `python3 tools/test_exec_startup.py` after rebuilding. With Chromium
  and BPF both disabled use `tools/test_chromium_abi.py --bpf-off`.
  Build `//:rootfs_img //:rpi4_sd_img`, then run
  `python3 tools/check_chromium_images.py` with mtools on PATH.
  The QEMU ABI, D-Bus lifecycle, socket and startup checks passed, as did
  the host filter and DaveCC eBPF tests. The SD boot kernel and ext4
  partition matched their built artifacts byte for byte.
- Both source trees are required. DaveCC `f9b2fcf3` fixes linkage of
  namespace-scope constexpr arrays for `davebusd`. The Landlock work also
  requires the matching DaveCC Linux headers, trailing packed-attribute
  layout and pointer conversion fixes.
- Flight starts `dbus.ko` then `/bin/davebusd`. The launcher supplies the
  system and session addresses. `dbus_probe` and `dbus_probe --edge` test
  the live buses as root; `python3 tools/test_dbus.py` boots disposable
  QEMU images for the suite and restart checks. See [D-Bus support](docs/dbus.md).
  Chromium reached both buses without connection/address errors. UPower is
  absent, as on the reference bus. `flight status` sometimes waits for a TCP
  reply after startup, including with D-Bus disabled; test the buses directly.
- `sched_setattr` (274) and `sched_getattr` (275) operate on individual
  threads. Chromium passes back the 56-byte `SCHED_OTHER` attributes with
  a 100 ms runtime. DaveOS supports OTHER, FIFO and RR, not deadline
  scheduling or arbitrary fair slices. Test with `/bin/demo/posix267_demo`.
- `PTRACE_ATTACH` takes the TID from `/proc/PID/task`, including for
  `clone(CLONE_THREAD)` workers. Worker IDs are unique across processes;
  visibility still depends on the PID namespace. `/bin/demo/ptrace_demo`
  checks independent stops, register access and debugger teardown. A
  successful attach is not by itself an end-to-end Crashpad dump test.
- The OOM score warning is a missing `/proc/PID/oom_score_adj`, not an OOM
  event. DaveOS has no Linux-style OOM victim selection policy yet.
- A reported `gdbus` SIGSEGV at `0xb9df17a0` was a SQLite page read in
  Chromium. Startup tracing showed concurrent shared file mappings choosing
  the same address across blocking disk reads. `Process::mmap` now pins the
  file and finishes those reads before selecting the range. The ABI test
  runs `mmap_demo --concurrent` against a competing PROT_NONE reservation.
  Two- and four-CPU QEMU launches on snapshots of the existing profile
  survived startup; the exact SIGSEGV wasn't reproduced before the fix.
- The ABI suite covers Linux pthread TLS, epoll after fork, vfork,
  namespaces as root and `dallison`, Landlock, MQ notifications, seccomp
  enforcement including SIGSYS and TSYNC, and TCP. Keepalive uses the socket's
  `TCP_KEEPIDLE`, `TCP_KEEPINTVL` and `TCP_KEEPCNT` when `SO_KEEPALIVE`
  is enabled. The loopback test checks probe and ACK traffic as root.
  The guest demo tests Landlock enforcement separately.
- DaveOS/libc changes include Linux clock IDs, errno handling for imported
  `syscall`, futex bitsets, safe `getrlimit` pointer validation, numeric
  `uname` releases for Linux binaries, sender credentials, and sparse
  PROT_NONE reservations. Eager page tables for a >1 TiB reservation stalled
  the guest. A concurrent text fault could also kill a process after another
  CPU had already mapped the code. Native `uname -r` is still Proxima Centauri.
- Verified Debian arm64 Chromium 156.0.8078.159 in QEMU/HVF with two CPUs,
  4 GiB, ramfb and USB input. **Sign in on the HDMI desktop** even if
  launching from serial. Drag the dark blue DaveWM title bar above the tabs,
  not the tab strip. Resize using the lower-right corner.
- With `daveos.html` open, moved the window, typed `dave` in the address
  bar, chose New tab from the three-dot menu and switched back. Also tested
  text selection, wheel scrolling and Page Down on a tall local page, resize,
  minimize and restore from the dock. When retesting, check that the popup
  stays above browser repaints and responds at its new screen position.
- **Use normal user networking for the Chromium launch test.** QEMU's
  `restrict=on` masked a delayed NSS failure on background connections.
  The old image aborted at `crypto/nss_util.cc:146` (`nss_error=-5925`,
  `libsoftokn3.so: file not found`) even with a `file:` URL. `ldd` misses
  the modules NSS loads dynamically. Rerun `fetch_chromium.sh` for old
  caches and rebuild the rootfs; a kernel-only update won't fix this.
  With the Debian NSS modules and SQLite installed, networked QEMU painted
  the page and the browser was still running after 50 seconds. Check for
  `cert9.db`, `key4.db` and `pkcs11.txt` under `$HOME/.local/share/pki/nssdb`.
  UPower and `ftruncate` warnings also occurred on success.
- Linux PIE, non-PIE, dirent/signal, threads, dynamic loading, zygote,
  alternate stack, time, futex and mmap demos passed. The mmap test includes
  an intentional child SIGSEGV. `libc_demo` passed the read-only rlimit test
  but expects one CPU (150) and no init reaper (210) in a shell boot.
  DaveCC's AArch64 exec suite went from 1128 passes and 11 failures to 1130
  passes and 9 failures.
- Build `//:rpi4_sd_img` with mtools available. The image is
  `bazel-bin/daveos-rpi4.img`. The user flashes the whole SD image, not just
  the kernel. The boot files and root partition were checked, including the
  packaged Chromium ELF SHA-256
  `a6999929cf04094a69e739681d70866c3e8c09e3c7f4cd1ee7215ccff933a9cc`.
  Next: boot the Pi with HDMI0, sign in, run the local-page command above,
  and check focus, typing and scrolling. Keep TODO 332 open for hardware.

## Hard rules

1. DaveOS builds only with DaveCC (`@davecc//:davecc`) from `../c_compiler`.
   DaveCC bugs are fixed in `~/c_compiler`. Do not change DaveOS to dodge
   them. See `.cursor/rules/davecc-bugs.mdc`.
2. QEMU boot wait ≤ 10 seconds unless a named longer step is required
   (Chromium page load, a sleeping userspace program). See
   `.cursor/rules/kernel-boot-wait.mdc`.
3. Do not enlarge `THREAD_KSTACK_SIZE` (currently 65536).
4. `make smoke` uses a private image and no hostfwd. Chromium is not part
   of default smoke.
5. Do not commit the ~270 MB Chromium ELF or `user/linux-dyn/chromium/`.
   Fetch it on the new machine.
6. Python and Java are out of the DaveOS build (`pkg_python`/`pkg_java`
   are `False`).
7. Pi is at `192.168.86.33`. The user flashes Pi images themselves.
8. Do not attach `davedb` or `strace` to Chromium unless necessary.
9. Guest `/bin/sh` has no `case`, no `-E`, and no `tail -N`. `/bin/bash`
   exists.
10. `scp` to the guest fails. Copy with
    `ssh -p 2222 root@localhost 'cat > /path' < local`.
11. Do not overwrite `/lib/libcdaveos.so` in place over SSH. Write
    `/tmp/libcdaveos.so.new` then `mv`.

## What another computer must clone

```bash
cd ~
git clone https://github.com/dallison/daveos.git
git clone https://github.com/dallison/c_compiler.git
```

Sibling checkouts are required: `~/daveos` and `~/c_compiler`.

Host tools used here:

- Apple Silicon macOS
- Homebrew `bazel`, `qemu-system-aarch64`
- Docker or Colima, for `fetch_chromium.sh` (`debian:bookworm`, `--platform linux/arm64`)
- `/opt/homebrew/opt/e2fsprogs/sbin/debugfs` to extract tombstones from the rootfs

Always build with the arm64 Bazel:

```bash
arch -arm64 /opt/homebrew/bin/bazel ...
```

A plain `bazel` from some shells starts an x86_64 server under Rosetta.

## Fetch, build, boot

```bash
cd ~/c_compiler
arch -arm64 /opt/homebrew/bin/bazel build //:davecc //:libc_daveos_shared

cd ~/daveos
./user/linux-dyn/fetch_chromium.sh
python3 tools/check_linux_imports.py \
  --export-lib-dir user/linux-dyn/chromium/lib \
  user/linux-dyn/chromium/usr/lib/chromium/chromium

arch -arm64 /opt/homebrew/bin/bazel build //:kernel //:rootfs_img
./start_hdmi.sh
```

`start_hdmi.sh` builds `//:rootfs_img` and `//:qemu_window`, then execs
`bazel-bin/qemu_window.sh`. It does not launch Chromium.

HDMI QEMU used here:

- `qemu-system-aarch64 -M virt,gic-version=3 -cpu host -accel hvf -smp 2 -m 4096 -display cocoa`
- ramfb + virtio-blk rootfs
- USB keyboard and tablet
- `daveos.hdmi=1`, davewm, `/bin/xserver` on `/tmp/.X11-unix/X0` (`DISPLAY=:0`)
- SSH: `ssh -p 2222 root@localhost` with empty password
- Console getty does not set `DISPLAY`

Chromium rootfs is 6291456 × 512 B blocks (3 GiB). Packed Chromium PIE is
Debian bookworm **156.0.8078.159**, about 283052960 bytes, runtime bias
`0xb0000000`. Linux `AT_PHDR` for that mapping is `0xb0000040`.

For a private test image, copy `bazel-bin/rootfs.img` to a writable file
and boot that copy. Do not share the live HDMI image.

## Plan status

| Todo | Status |
| --- | --- |
| fetch-chromium | done |
| loader-imports | done |
| libc-gaps | done |
| first-start | verified in QEMU (non-root multiprocess sandbox) |
| x11-window | verified in QEMU |
| page-load | local page and input verified in QEMU |

## What already works

- `fetch_chromium.sh` copies Debian Chromium, recursive `.so` files, fonts
  and fontconfig. `pkg_chromium=True` packs the tree and DaveOS launcher.
- `ld-daveos` searches the Chromium library paths. `libc.so.6` maps to
  `libcdaveos.so`. `ld-linux-aarch64.so.1` redirects to `ld-daveos`.
- Large PIE exec works. Chromium maps at `0xb0000000`.
- Missing Chromium libc/libm/pthread leftovers were added, including
  `wcsnrtombs`, GNU vs XSI `strerror_r`, `sincos`, pthread names, and
  `sched_getaffinity`.
- Kernel/proc gaps already closed for earlier Chromium failures:
  absolute `openat`, `O_CLOEXEC`, `/proc/` `O_DIRECTORY`,
  `/proc/self/task` nlink, `/proc/PID/auxv`, mapped `AT_PHDR`,
  fpsimd / `NT_PRFPREG` size 528, `NT_ARM_TLS`, crashpad maps format,
  `mprotect` length 0, inotify `max_user_watches`,
  `/sys/devices/system/cpu/{possible,present,online,kernel_max}`,
  `SO_PASSCRED`, `PR_SET_VMA`, `PR_CAPBSET_READ`, `SS_AUTODISARM`.
- Chromium statically links libc++ and exports `malloc`/`calloc`/`free`.
  `ld-daveos` searches the program first, so Chromium malloc interposes
  libc. libc `calloc` must call `malloc@plt`. `__sched_cpualloc` /
  `__sched_cpufree` were fixed so PartitionAlloc memory is not freed as a
  Dave heap block.
- Handled user faults currently print a serial dump from
  `kernel/proc/fault.cc`. That diagnostic can come out once dumps are no
  longer needed.
- Scheduler/uthread kstack-lifetime hardening is in
  `kernel/sched/uthread.cc` and `kernel/sched/sched.cc`. The original
  Chromium halt was `fault: kernel stack overflow` after MemoryInfra
  died. That path has not been re-proven.

## Historical diagnostics (before the QEMU milestone)

The following run, compiler notes, gaps and suggested steps describe the
previous handoff. Use the latest verification above for current status.

The user ran this from the HDMI console:

```text
export DISPLAY=:0
/usr/bin/chromium file:///usr/share/chromium/daveos.html
```

Observed, in order:

1. `sigaltstack: Invalid argument (22)` from crashpad
2. `syscall: unsupported 444` (landlock)
3. D-Bus connect failures (`/run/dbus/system_bus_socket` missing; session
   bus address unparsable)
4. `Failed to initialize a udev monitor`
5. `Zygote could not fork: process_type gpu-process ... child_pid -1`
   This message is also printed when the child dies before the PID
   handshake.
6. MemoryInfra `SIGTRAP` / `brk #1`
7. crashpad dump failures: ptrace, maps, missing cpufreq sysfs,
   `clock_gettime: Invalid argument`
8. `fault: kernel stack overflow` and halt

Later diagnosis of the MemoryInfra `brk #1`:

- glibc `mbstate_t` is 8 bytes. The old DaveCC layout was 12 bytes.
  Chromium libc++ conversion smashed an adjacent `std::string`.
- AAPCS64 returns trivial aggregates of size 1..16 in `x0`/`x1`. DaveCC
  previously returned every struct through hidden `x8`. `div(0, 10)` made
  `x8` look like a null sret pointer.

Both of those compiler/libc bugs have source fixes. They have not been
re-verified on a successful Chromium HDMI boot.

## DaveCC AArch64 ABI work in `~/c_compiler`

Uncommitted compiler changes implement integer-register returns for
trivial AArch64 aggregates of size 1..16:

- `TypeReturnedInAArch64IntegerRegisters` in `backend/codegen.c`
- IR `resultagg` / `captureagg`
- AArch64 `resulti1` lives at the **end** of the opcode enum. Inserting it
  between `resulti` and `resultf` shifts `asm`/`loc` and crashes
  `ProgramEmitInlineAsm`.
- HFA/HVA SIMD returns still use the old hidden-pointer path.
- C++ non-trivial copy/destructor still uses sret.
- Named RVO aliases the hidden `x8` slot only for hidden-pointer returns.
- C++26 default-initialized locals are physically zeroed. NRVO locals
  must stay stack slots when the return is in registers.
- Elidable struct-return construction into `struct_return_value` is
  skipped for register-returned aggregates.
- Constexpr p-code switches `compiler->target` to `"P-CODE"` without
  changing `target_name`. Register returns are enabled only when
  `compiler->target->name` is `"aarch64"`.

The last ABI bug found, and the one that made the rebuilt kernel die in
`vfs init`:

A call that returns `T&` / `T&&` yields a pointer, even when the
expression type is a small aggregate. `GenerateFunctionCall` was treating
`std::move(pair)` as a register-returned pair, storing the pointer, and
then passing the address of that stored pointer. `pair.first` then read
the pointer bits.

Fix: skip `captureagg` / `capturev` when `returns_reference` is true.
See `c_compiler/backend/expr_codegen.c`.

Host checks after that fix, interpreter exit 0:

- `/tmp/pair_move.cpp` equivalent: `Holder(std::move(pair))`
- `cxx_testsuite/tests/exec/0006_constructor_initializers.cpp`
- `std::string(std::string_view)`
- `vector<string>::emplace_back(string_view)` including a heap string

Those `/tmp` files are not in git.

## Last private boot, before the `std::move` fix

Kernel rebuilt with the aggregate-return ABI, but before the
reference-return capture fix, died during `vfs init`:

```text
fault: kernel sync exception
insn 382a6a9f  strb wzr, [x20, x10]  x20=0  x10=0
pc  ffffff80400023ac
```

Backtrace:

```text
std::string::__reserve_for
std::string::__assign_raw
std::string(std::string_view)
construct_at / vector::emplace_back
Vnode::add_child
pty_make_pts_root
Vfs::init
```

`allocate` returned null, then the NUL store wrote through that pointer.
`add_child` does `child_names_.emplace_back(name)`. That path uses
reference-returning helpers. The `std::move` capture bug is the leading
explanation. **This boot was not retried after the capture fix.**

A kernel/rootfs rebuild of that fix was started on the old machine and
was still compiling when this handoff was written. Do not trust any
local `bazel-bin` artifacts. Rebuild from the pushed sources.

`//cxx_testsuite:exec_aarch64` after the earlier ABI work, before the
`std::move` fix: `pass=1040 fail=99`. A rerun after the capture fix was
also still running. Re-run the suite on the new machine.

## Remaining Chromium gaps

- Earlier builds intermittently stalled at startup or on relaunch.
  If this recurs, check that `xserver` and
  `davebusd` are up and that the X11 client has focus; capture serial and
  QEMU CPU state if even the serial shell stops responding. OOM-score,
  disk cache, udev, GSettings and UPower diagnostics occurred on successful
  runs too.
- In QEMU, Ctrl+T opened the new tab but a second Dave Terminal also
  appeared. Subsequent Ctrl+W keystrokes missed the browser in one run.
  Clicking inside Chromium before closing each tab worked; the restarted
  browser exited 0 with no Crashpad processes left. Check desktop shortcut
  handling separately from renderer responsiveness.
- Landlock now implements filesystem ABI 1 (444–446) with `O_PATH` and
  `PR_SET_NO_NEW_PRIVS`. It limits each ruleset to 128 path rules and each
  thread to 16 layers. Later ABI features such as network rules and
  TRUNCATE are not advertised.
- The original missing buses are now supplied by DaveOS. There is no
  UPower, BlueZ, login1, desktop portal or service activation yet.
- No udev.
- xserver `QueryExtension` / `ListExtensions` still return empty 32-byte
  replies. Chromium links `libXext`, `libXcomposite`, `libXdamage`,
  `libXfixes`, `libXrandr`, `libxkbcommon`.
- Fonts are packed. Confirm fontconfig and NSS CAs before
  `https://example.com`.

## Suggested next steps

1. Have the user flash the verified whole Pi 4 image. Boot with HDMI0,
   keyboard, mouse and networking, then log in as `dallison`.
2. Repeat the local page, omnibox sandbox status, child `/proc` checks,
   new tab, shutdown and restart checks above. Record the hardware results
   before closing TODO 332.

## Main files

DaveOS:

- `AGENT_HANDOFF.md` (this file)
- `daveos_config.bzl` (`pkg_chromium`, python/java off)
- `user/linux-dyn/fetch_chromium.sh`
- `user/linux-dyn/collect_chromium_libs.py`
- `user/linux-dyn/BUILD.bazel`, `BUILD.bazel`
- `user/ld/ld-daveos.c`
- `tools/check_linux_imports.py`
- `kernel/proc/process.cc`, `kernel/proc/syscall.cc`, `kernel/proc/fault.cc`
- `kernel/fs/procfs.cc`, `kernel/fs/sysfs.cc`, `kernel/fs/epoll.cc`
- `kernel/sched/uthread.cc`, `kernel/sched/sched.cc`
- `user/xserver/server.cc`
- `start_hdmi.sh`

DaveCC / libc:

- `c_compiler/backend/codegen.c`, `expr_codegen.c`, `statement_codegen.c`
- `c_compiler/aarch64/aarch64_codegen.c`
- `libc/include/wchar.h`, `libc/mbstate_priv.h`, `libc/wchar.c`, `libc/uchar.c`
- `libc/glibc_leftover.c`, `libc/glibc_compat.c`, `libc/threads.c`
- `libc/posix_daveos.c` (also compiled into interpreter `libc_aarch64`)
