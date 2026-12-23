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

## Current status (2026-12-23 afternoon)

The JDK is mostly built. `java -version` on DaveOS has not been run.

Already produced on the original machine (these `/tmp` artifacts will **not**
exist on a new computer):

| Artifact | Path | Notes |
|---|---|---|
| `libjvm.so` | `.../support/modules_libs/java.base/zero/libjvm.so` | 39 MB, linked |
| `java` launcher | `.../jdk/bin/java` | DaveOS aarch64 ELF |
| Other launchers | `javac`, `jar`, … | present under `jdk/bin` |
| Native objects | `support/native` | ~556 `.o` files |
| Module libs | `support/modules_libs` | 28 `.so` files |
| Exploded image | `jdk/lib/modules` | **missing** |
| `libfontmanager.so` | | **not linked**; HarfBuzz still fails |

Last `make JOBS=10` failed at 15:20 on HarfBuzz / `java.desktop`, plus
`LinuxSocketOptions.c`, `OperatingSystemImpl.c`, and jpackage. Later compiler
and libc edits landed after that make. Re-run make after rebuilding davecc
and refreshing the sysroot.

`java` is not installed on the DaveOS rootfs. The kernel has not been rebuilt
with the socket-timeout / `dl_iterate` / cache-maintenance changes.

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

Then populate `/tmp/daveos_host_lib_new` and `/tmp/daveos-jdk/sysroot` from the
just-built libc. Copy **every** header under `~/c_compiler/libc/include`, not
only the ones that existed at the last JDK configure. After any libc header
edit, recopy that header into the sysroot.

```bash
# Host libs used by the wrappers
mkdir -p /tmp/daveos_host_lib_new
# Copy bazel-bin libc/crt objects the same way the first machine did:
# libcdaveos.a, libc.a, libcdaveos.so, libc.so, crt0.o, libm.so, ...

# Sysroot
mkdir -p /tmp/daveos-jdk/sysroot/usr/include /tmp/daveos-jdk/sysroot/usr/lib
cp -R ~/c_compiler/libc/include/. /tmp/daveos-jdk/sysroot/usr/include/
# Copy the DaveOS libc/libm/libpthread/libdl/librt/crt into sysroot usr/lib
# and sysroot lib as needed. Then rebuild the third-party deps below.
```

The original sysroot also contains DaveCC-built copies of:

- zlib 1.3.1
- libffi (also now a DaveOS Bazel package: `@libffi_src`)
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
  --build=aarch64-apple-darwin25.6.0 \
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

These are required for the JVM and have not been verified in a rebuilt kernel:

- `SO_RCVTIMEO` / `SO_SNDTIMEO` (`kernel/fs/fdtable.cc`, `kernel/sched/thread.h`, sockets, `syscall.cc`)
- `DAVEOS_SYS_DL_ITERATE` for `dl_iterate_phdr`
- `termios.c_line`, `EHOSTDOWN`
- EL0 cache maintenance: `SCTLR_EL1.UCI` / `UCT` in `mmu_enable.S` and `smp.S`
- Process / scheduler / pipe / top changes that landed with the same port
- libffi 3.4.7 packaged for the rootfs (`MODULE.bazel`, `third_party/BUILD.libffi`, `user/libffi/`)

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
- Partial enclosing-class substitution for member-template defaults that still
  name a class parameter (`Iter2 = Iter`). `CompleteTemplateArguments` tries
  `SubstituteDefaultTypeEnclosingArguments`. That helper still fails when the
  owner used during the call is the primary class `S` / `Trait` with no
  concrete arguments.
- Temporary `ENCL` / `COPY` `fprintf` debug in `type_template_instantiate.c`
  has been removed.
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

`1100_….cpp` has only runtime checks, so `-fsyntax-only` can succeed while
`Trait<int>::value` is still wrong. Prefer a `static_assert` on the real
HarfBuzz shape:

```cpp
template<int p> struct hb_priority : hb_priority<p-1> {};
template<> struct hb_priority<0> {};
static constexpr hb_priority<2> hb_prioritize{};
template<typename Iter>
struct Trait {
  template<typename Iter2 = Iter>
  static true_type impl(hb_priority<1>);
  static false_type impl(hb_priority<0>);
  static constexpr bool value = decltype(impl(hb_prioritize))::value;
};
static_assert(Trait<int>::value, "source");
```

That `static_assert` still fails. `hb_is_source_of` in
`src/java.desktop/share/native/libharfbuzz/hb-iter.hh` is the same pattern
(`decltype(impl(hb_prioritize))::value`). When it is false, `ArrayOf::serialize`
rejects the iterator overload and HarfBuzz dies on
`out->serialize(c->serializer, + iter())`.

## Current blockers

Fix these in `~/c_compiler` unless the failure is a DaveOS kernel bug.

### 1. Member-template default naming the class parameter

When a class template member body is analyzed, the owner can still be the
primary struct (`Trait`, `S`) with `tag_symbol->type->template_arguments == NULL`.
`StructConcreteTemplateArguments` then returns NULL, `Iter` stays dependent,
and the defaulted candidate is discarded.

Outside the class, `S<int>::impl(0)` works because `S<int>` is instantiated
first and the copied default no longer mentions `Iter`. Inside a member, or
in a class-scope `static constexpr` initializer using `hb_prioritize`, it
still fails.

Likely direction: instantiate / retarget the member onto the concrete class
before analyzing the body, or recover enclosing arguments from the current
function, instantiation table, or use-site type
(`MemberFunctionEnclosingClassArguments` already exists for other paths).

### 2. Remaining HarfBuzz failures with the current compiler

Recompiled after the conversion fix; still failing:

- `hb-ot-face.cc`, `hb-ot-font.cc`: `glyf_accelerator_t` has no `hmtx` /
  `vmtx` / `gvar` (template `Glyph::get_points` instantiated against an
  incomplete or failed accelerator), `serialize` / `hb_array_t`, GDEF
  conversions
- `hb-ot-color.cc`: ambiguous `StructAtOffset`
- `hb-aat-layout.cc`: deduction, `GDEF*` conversions, pointer arithmetic

Last make also failed `hb-aat-map.cc`, `hb-common.cc`, `hb-face-builder.cc`,
`hb-ot-cff1-table.cc`, `hb-ot-cff2-table.cc`. Re-check those after the
`hb_is_source_of` fix; some errors may be cascade.

Compile one HarfBuzz TU with the flags in the JDK failure log, or reuse
`/tmp/hbflags.txt` if that file still exists on the original machine.

### 3. libc / sysroot leftovers

On the original machine, after the last header edits:

- `OperatingSystemImpl.c` compiles (`sys/procfs.h` is present)
- `LinuxSocketOptions.c` still fails: sysroot `errno.h` is missing
  `EPFNOSUPPORT` (libc copy has it; sysroot copy is stale), and sysroot
  `netinet/in.h` is missing `IP_MTU_DISCOVER` / `IP_PMTUDISC_*`
- Last make also failed jpackage `JvmLauncher.cpp` / `Package.cpp`
  (`JpError` / `runtime_error` conversion)

A new machine should copy the committed libc headers into the sysroot and
recompile those files before assuming the errors remain.

### 4. Finish the image, install, boot

1. Keep fixing until `make JOBS=10` produces
   `build/linux-aarch64-zero-release/jdk/lib/modules` and a complete exploded
   image.
2. Install `java` and the JDK image onto DaveOS. There is no install rule yet.
3. Rebuild the kernel: `cd ~/daveos && bazel build //:kernel` (or the usual
   image target that picks up kernel + rootfs).
4. Boot QEMU and run `java -version`. Wait at most 10 seconds unless a named
   longer step is required.

## Immediate next steps

1. Pull both repos. Confirm `~/daveos/AGENT_HANDOFF.md` and
   `~/c_compiler/HANDOFF.md` are present.
2. Rebuild davecc. Run the hotspot frontend test and the `hb_prioritize`
   `static_assert` above.
3. Fix the member-template default / `hb_is_source_of` bug.
4. Recopy libc headers into the sysroot. Rebuild host libs if libc sources
   changed.
5. If `/tmp/daveos-jdk` is missing, run `ports/openjdk/setup.sh`, rebuild the
   sysroot and third-party deps, then configure.
6. `make JOBS=10` and keep fixing compiler/libc/linker bugs.
7. Install Java, rebuild the kernel, QEMU `java -version`.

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
