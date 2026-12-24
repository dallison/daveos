# Agent handoff — TODO 218 Java / OpenJDK Zero

**Date:** 2026-12-23  
**Workspace:** `~/daveos` (`https://github.com/dallison/daveos.git`, branch `main`)  
**Compiler/libc/linker:** `~/c_compiler` (`https://github.com/dallison/c_compiler.git`, branch `master`)  
DaveOS pulls DaveCC with `local_path_override` from `../c_compiler`.

This is work in progress. Another machine needs **both** repos at the commits
that contain this file. `/tmp/daveos-jdk` is not in git.

Do not commit unless asked. Do not touch heap locking.

## Goal

Finish TODO 218: get Java working on DaveOS so Bazel can run later.

- OpenJDK 21.0.9+10 Zero, GPLv2 with Classpath Exception
- Never work around DaveCC, libc, or linker bugs in DaveOS or OpenJDK
- After the JDK builds: install `java`, rebuild the kernel, verify `java -version` in QEMU

TODO 218 text: `TODO.md` line 397. Item 313 (Bazel in DaveOS) depends on this.

## Hard rules

1. DaveCC bugs → fix in `~/c_compiler`. See `.cursor/rules/davecc-bugs.mdc`.
2. QEMU boot wait ≤ 10 seconds unless a named longer step is required. See `.cursor/rules/kernel-boot-wait.mdc`.
3. `PATH` must include `/usr/local/bin:/tmp/daveos-jdk/bin:/tmp/daveos-jdk/host-tools`.
4. Unset leftover `CFLAGS` / `CXXFLAGS` / `LDFLAGS` / `AR` / `NM` / `RANLIB` / `PKG_CONFIG_SYSROOT_DIR` before OpenJDK `make`.
5. Rebuild davecc with `arch -arm64 /opt/homebrew/bin/bazel build //:davecc` from `~/c_compiler`.

## What another computer must clone

```bash
cd ~
git clone https://github.com/dallison/daveos.git
git clone https://github.com/dallison/c_compiler.git
```

Sibling checkouts are required: `~/daveos` and `~/c_compiler`.

Also needed on the host:

- Apple Silicon macOS, Homebrew `bazel`, `qemu`, `autoconf`, `llvm` (`llvm-nm`)
- Boot JDK 21 at `/opt/homebrew/opt/openjdk@21`
- Network for the OpenJDK tarball and DaveOS Bazel archives (`libffi`, etc.)

## Current status (2026-12-23 evening)

OpenJDK Zero runs on DaveOS. In QEMU the stock launcher prints
`openjdk version "21.0.9-internal"` and the `OpenJDK 64-Bit Zero VM` banner.
The guest's own `javac` compiled `Hello.java`; `java Hello` printed the
guest Java version, ran a lambda on a new Java thread, joined it and
returned 0. Check the output as well as the
exit status: the crash reporter has returned status 0 after fatal errors.

This is a five-module development image, not a full JDK. `java.desktop`
still needs DaveCC work on HarfBuzz. Bazel has not been tested in the guest.
Neither the OpenJDK build tree nor the packaged runtime is tracked in git.

From the configured tree (see below), build and install the runtime:

```bash
cd /tmp/daveos-jdk/jdk21u-jdk-21.0.9-10
make JOBS=10 hotspot-libs java.base-java java.base-libs java.base-launchers java.base-copy
make JOBS=10 java.compiler-jmod jdk.zipfs-jmod jdk.internal.opt-jmod jdk.compiler-jmod jrtfs-jar
cd ~/daveos
sh ports/openjdk/package.sh --compiler
arch -arm64 /opt/homebrew/bin/bazel build //:kernel //:rootfs_img //:qemu_cmd
python3 tools/test_java.py
python3 tools/test_java.py --compiler
```

The smoke test compiles `ports/openjdk/JavaSmoke.java` with the boot JDK by
default. `--compiler` copies the source instead and runs `/bin/javac` in the
guest. Both run on a disposable copy of the rootfs on Apple Silicon.
It requires the Zero version banner, completion message and normal exit.
It covers exception propagation, NIO temp files, a gzip round trip, four
threads, lambda linkage and `System.gc()`.

Both smoke modes printed `Java smoke passed` and exited 0 after rebuilding
all 918 native runtime objects and the compiler launcher. The kernel smoke
suite, with the temporary thread-only early exit removed, stops separately
at `pipe_fanout: socket zcopy failed` (status 256). The DaveCC HotSpot and
GNU version-script tests pass; the broader C++ suites still have the same
seven syntax and nine AArch64 execution failures as before these fixes.

The package script uses the host JDK's `jmod` and `jlink` on the cross-built
classes, launchers, libraries, configuration and license notices. Bazel
installs `build/openjdk.tar` under `/opt/java` and links `/bin/java` and
`/bin/javac` to the launchers. For just `java.base`, omit the second make
command, package with `--base` and omit the `--compiler` smoke test. To
package a full image after `make images`, run the package script with no
arguments. Remove the tarball to build without Java.
After a compiler change rebuild native objects, not just the final DSO:
OpenJDK's make does not track the contents of the compiler behind a wrapper.

## Trees and artifacts

| What | Path |
|---|---|
| OpenJDK patch + wrappers | `~/daveos/ports/openjdk/` |
| OpenJDK source (local) | `/tmp/daveos-jdk/jdk21u-jdk-21.0.9-10` |
| Build dir | `build/linux-aarch64-zero-release` |
| Last make log | `build/linux-aarch64-zero-release/build.log` |
| Sysroot | `/tmp/daveos-jdk/sysroot` |
| Cross wrappers | `/tmp/daveos-jdk/davecc-daveos`, `davecc-daveos++` |
| Host libs for wrappers | `/tmp/daveos_host_lib_new` |
| Third-party sysroot deps | `/tmp/daveos-jdk/deps` |
| Boot JDK | `/opt/homebrew/opt/openjdk@21` |
| Compiler handoff pointer | `~/c_compiler/HANDOFF.md` |

OpenJDK source patches that must be reapplied on a new machine:

- `make/autoconf/{basic,build-performance,flags-cflags,flags-ldflags,flags-other,flags,jdk-options,toolchain}.m4`
- HotSpot `TARGET_COMPILER_davecc` in byteswap / clz / ctz / debug / reverse_bits / asan
- New `src/hotspot/share/utilities/globalDefinitions_davecc.hpp`
- New `src/hotspot/share/utilities/compilerWarnings_davecc.hpp`

Those diffs are in `ports/openjdk/openjdk-21-daveos.patch`.

## Recreate the JDK tree on a new computer

```bash
# 1. Compiler
cd ~/c_compiler
arch -arm64 /opt/homebrew/bin/bazel build //:davecc //:daveld //:archivist
arch -arm64 /opt/homebrew/bin/bazel build //:libc_daveos //:libc_daveos_shared

# 2. OpenJDK sources, DaveCC patch, wrappers
sh ~/daveos/ports/openjdk/setup.sh
```

`setup.sh` expects the unpacked directory `/tmp/daveos-jdk/jdk21u-jdk-21.0.9-10`.
If the GitHub tag extracts under another name, rename it. The original tarball
on the first machine was `/tmp/daveos-jdk/jdk21.tar.gz`.

Export the same DaveOS libc, CRT, libffi and zlib that ship on the guest.
Refresh this after compiler or libc changes. Keep `DAVECC_LIB_DIR` exported
when using the wrappers, including while building configure dependencies.

```bash
cd ~/daveos
arch -arm64 /opt/homebrew/bin/bazel build //ports/openjdk:sysroot
mkdir -p /tmp/daveos-jdk/sysroot
tar -xf bazel-bin/ports/openjdk/sysroot.tar -C /tmp/daveos-jdk/sysroot
export DAVECC_LIB_DIR=/tmp/daveos-jdk/sysroot/usr/lib
```

The original sysroot also contains DaveCC-built copies of:

- zlib 1.3.1 and libffi 3.4.7 (provided by `//ports/openjdk:sysroot`)
- freetype 2.13.3 (`--without-png --without-brotli --without-harfbuzz`)
- fontconfig 2.15.0, expat 2.6.4
- alsa-lib 1.2.12, cups 2.4.11
- X11 stack: xorgproto, xtrans, xcb-proto, libxcb, libXau, libXdmcp, libX11,
  libXext, libXrender, libXrandr, libXi, libXfixes, libXtst, libXt, libICE, libSM

Those were configured with `CC=/tmp/daveos-jdk/davecc-daveos`,
`--host=aarch64-linux-gnu`, `--prefix=/tmp/daveos-jdk/sysroot/usr`,
`--with-sysroot=/tmp/daveos-jdk/sysroot`. Example: `deps/freetype-configure.log`.

Configure OpenJDK only after the sysroot has libc, libffi, freetype, and the
other libraries configure probes:

```bash
export PATH="/usr/local/bin:/tmp/daveos-jdk/bin:/tmp/daveos-jdk/host-tools:$PATH"
unset CFLAGS CXXFLAGS LDFLAGS AR NM RANLIB PKG_CONFIG_SYSROOT_DIR
cd /tmp/daveos-jdk/jdk21u-jdk-21.0.9-10
bash configure \
  --build=aarch64-apple-darwin$(uname -r) \
  --host=aarch64-linux-gnu \
  --target=aarch64-linux-gnu \
  --with-boot-jdk=/opt/homebrew/opt/openjdk@21 \
  --with-build-jdk=/opt/homebrew/opt/openjdk@21 \
  --with-jvm-variants=zero \
  --with-toolchain-type=davecc \
  --with-toolchain-path=/tmp/daveos-jdk/bin \
  --with-daveos-sysroot=/tmp/daveos-jdk/sysroot \
  --disable-warnings-as-errors \
  --with-native-debug-symbols=none \
  --disable-precompiled-headers \
  CC=/tmp/daveos-jdk/davecc-daveos \
  CXX=/tmp/daveos-jdk/davecc-daveos++
make JOBS=10
```

`--build` must match the new host. On Apple Silicon it stays
`aarch64-apple-darwin…`.

## DaveOS changes already in this tree

The rebuilt kernel and userland include:

- `SO_RCVTIMEO` / `SO_SNDTIMEO` (`kernel/fs/fdtable.cc`, `kernel/sched/thread.h`, sockets, `syscall.cc`)
- `DAVEOS_SYS_DL_ITERATE` for `dl_iterate_phdr`
- `termios.c_line`, `EHOSTDOWN`
- EL0 cache maintenance: `SCTLR_EL1.UCI` / `UCT` in `mmu_enable.S` and `smp.S`
- Process / scheduler / pipe / top changes that landed with the same port
- libffi 3.4.7 packaged for the rootfs (`MODULE.bazel`, `third_party/BUILD.libffi`, `user/libffi/`)
- libz.so.1, loader dependency search and TLS, `mincore`, and kernel-backed
  `pthread_getattr_np` stack bounds. `/proc/self/exe` follows the launcher's
  symlink so `$ORIGIN/../lib` finds `libjli.so`.

`.vscode/` is local editor state and is not part of this work.

## Compiler / libc work already in `~/c_compiler`

The `c_compiler` working tree is a large OpenJDK-driven set of DaveCC, daveld,
archivist, and libc changes, plus tests. Highlights that matter for the
current blocker:

- Range-for uses ADL-only `begin`/`end`; using-directives are ignored for ADL
- Conversion-operator template deduction subtracts the enclosing
  `template_parameter_base`. Isolated `Loader<Incomplete>` conversion and
  `cxx_testsuite/tests/syntax/pass/0656_conversion_operator_incomplete_class_argument.cpp`
  pass. HarfBuzz lazy-loader conversions that failed at 15:20 no longer appear
  in a fresh `hb-ot-face.cc` compile.
- Enclosing-class template defaults, late member definitions, inherited
  allocation operators, static function pointer arguments, complete-class
  layout, inline variable guards, for-init destruction and AArch64 `va_start`.
- libc `sscanf` handles long scansets and suppressed conversions used by
  HotSpot's method matcher. `libjvm.so` should have no unresolved weak C++
  imports; the optional `collector_func_load` is intentional.
- AArch64 `pusharg` preserves the producer's width when passing a narrowed
  argument. Otherwise Zero's exception handler continuation of -1 became
  4294967295 and the interpreter fetched a bytecode 4 GiB past the method.
  Stack copies use the argument type, including for null pointers. FP
  variable registers carry their declared precision so `SharedRuntime::f2i`
  and `f2l` convert from `s8` rather than `d8`.
  DaveOS stdio defines `P_tmpdir` so the JDK uses `/tmp` for temporary files.
- Class declarations hide ordinary names imported by `using namespace`
  as well as their tags. Deleted copy operations propagate through arrays
  of records. The corresponding HarfBuzz `AAT::Lookup` diagnostics are gone
  and `hb-ot-math.cc` compiles.
- libc headers added or extended for the JDK: `malloc.h`, `sys/procfs.h`,
  `netinet/tcp.h` (`SOL_TCP`, `TCP_KEEPIDLE`, `TCP_QUICKACK`, …),
  `netinet/in.h` (`IP_MTU_DISCOVER`, `IP_PMTUDISC_*`), `errno.h`
  (`EPFNOSUPPORT` on the DaveOS branch), plus many POSIX/Linux headers.

Useful tests:

```bash
cd ~/c_compiler
DAVECC_INCLUDE_DIR=~/c_compiler/libc/include \
  bash tests/cxx_hotspot_frontend_test.sh bazel-bin/davecc

bazel-bin/davecc -fsyntax-only -std=c++20 \
  cxx_testsuite/tests/exec/1100_member_template_default_names_class_parameter.cpp
bazel-bin/davecc -fsyntax-only -std=c++14 \
  cxx_testsuite/tests/syntax/pass/0656_conversion_operator_incomplete_class_argument.cpp
```

`1100_….cpp` passes at runtime. Use the AArch64 execution suite, not just
`-fsyntax-only`, for the new template, lifetime, varargs and scanf tests:

```bash
arch -arm64 /opt/homebrew/bin/bazel test //:cxx_hotspot_frontend_test //:gnu_version_script_test
arch -arm64 /opt/homebrew/bin/bazel test -k //cxx_testsuite:lexical //cxx_testsuite:syntax //cxx_testsuite:exec_aarch64
```

## Remaining full-JDK work

Run `make -k JOBS=10 images` after refreshing the sysroot. Remaining
`java.desktop` failures include `OT/glyf/Glyph.hh` (`gvar` and `vmtx`
member lookup), `hb-aat-layout-just-table.hh` (an enum tag hidden by
an enumerator named `Priority`) and GPOS conversions. Reduce
each independent failure to a DaveCC test. The base runtime does not need
these desktop libraries. Once the full image builds, check the native
dependencies for each additional module and repeat the guest compiler test.

## Useful one-file compiles

```bash
# After a compiler rebuild, resume incrementally:
export PATH="/usr/local/bin:/tmp/daveos-jdk/bin:/tmp/daveos-jdk/host-tools:$PATH"
unset CFLAGS CXXFLAGS LDFLAGS AR NM RANLIB PKG_CONFIG_SYSROOT_DIR
cd /tmp/daveos-jdk/jdk21u-jdk-21.0.9-10
make JOBS=10
```

Failing commands are also under
`build/linux-aarch64-zero-release/make-support/failure-logs` and
`support/native/**/*.o.cmdline`.
