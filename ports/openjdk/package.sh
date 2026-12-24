#!/bin/sh
# Stage a DaveOS JDK image or link a modular image from the cross build.
# Usage: sh ports/openjdk/package.sh [--base | --compiler | /path/to/images/jdk]
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
build=${JDK_BUILD:-${DAVEOS_JDK:-/tmp/daveos-jdk}/jdk21u-jdk-21.0.9-10/build/linux-aarch64-zero-release}
mkdir -p "$root/build"
work=$(mktemp -d "$root/build/openjdk.XXXXXX")
trap 'rm -rf "$work"' EXIT

image=${1:-"$build/images/jdk"}
if [ "$image" = --base ] || [ "$image" = --compiler ]; then
    tools=${BOOT_JDK:-/opt/homebrew/opt/openjdk@21}/bin
    mkdir "$work/jmods" "$work/legal"
    cp "$build/support/modules_legal/common/"* "$build/support/modules_legal/java.base/"* "$work/legal/"
    "$tools/jmod" create --target-platform linux-aarch64 --module-version 21.0.9 \
        --class-path "$build/jdk/modules/java.base" \
        --cmds "$build/support/modules_cmds/java.base" \
        --libs "$build/support/modules_libs/java.base" \
        --config "$build/support/modules_conf/java.base" \
        --legal-notices "$work/legal" "$work/jmods/java.base.jmod"
    modules=java.base
    if [ "$image" = --compiler ]; then
        for module in java.compiler jdk.compiler jdk.internal.opt jdk.zipfs; do
            cp "$build/images/jmods/$module.jmod" "$work/jmods/"
        done
        modules=java.base,jdk.compiler
    fi
    image="$work/runtime"
    "$tools/jlink" --module-path "$work/jmods" --add-modules "$modules" --output "$image"
fi

if [ ! -x "$image/bin/java" ] || [ ! -f "$image/lib/zero/libjvm.so" ] ||
   [ ! -f "$image/lib/modules" ] || [ ! -f "$image/legal/java.base/LICENSE" ]; then
    echo "Expected a cross-built OpenJDK Zero image in $image" >&2
    exit 1
fi
COPYFILE_DISABLE=1 tar -cf "$work/openjdk.tar" -C "$image" .
mv "$work/openjdk.tar" "$root/build/openjdk.tar"
echo "Staged OpenJDK for the next DaveOS rootfs build."
