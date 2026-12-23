#!/bin/sh
# Unpack OpenJDK 21.0.9+10, apply the DaveCC patch, and install cross wrappers.
# Does not build the sysroot or run make. See AGENT_HANDOFF.md.
set -eu

ROOT="$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)"
JDK_ROOT="${DAVEOS_JDK:-/tmp/daveos-jdk}"
SRC_NAME=jdk21u-jdk-21.0.9-10
TARBALL="${JDK_TARBALL:-$JDK_ROOT/jdk21.tar.gz}"
URL="${JDK_URL:-https://github.com/openjdk/jdk21u/archive/refs/tags/jdk-21.0.9-ga.tar.gz}"

mkdir -p "$JDK_ROOT/bin" "$JDK_ROOT/host-tools"

if [ ! -d "$JDK_ROOT/$SRC_NAME" ]; then
  if [ ! -f "$TARBALL" ]; then
    echo "Downloading $URL"
    curl -L --fail -o "$TARBALL" "$URL"
  fi
  tar -xzf "$TARBALL" -C "$JDK_ROOT"
  if [ ! -d "$JDK_ROOT/$SRC_NAME" ]; then
    extracted="$(find "$JDK_ROOT" -maxdepth 1 -type d -name 'jdk21u-*' | head -1)"
    if [ -n "$extracted" ] && [ "$extracted" != "$JDK_ROOT/$SRC_NAME" ]; then
      mv "$extracted" "$JDK_ROOT/$SRC_NAME"
    fi
  fi
  (cd "$JDK_ROOT/$SRC_NAME" && patch -p1 < "$ROOT/ports/openjdk/openjdk-21-daveos.patch")
fi

cp "$ROOT/ports/openjdk/davecc-daveos" "$JDK_ROOT/davecc-daveos"
cp "$ROOT/ports/openjdk/davecc-daveos++" "$JDK_ROOT/davecc-daveos++"
chmod +x "$JDK_ROOT/davecc-daveos" "$JDK_ROOT/davecc-daveos++"
ln -sfn "$JDK_ROOT/davecc-daveos" "$JDK_ROOT/bin/davecc"

cp "$ROOT/ports/openjdk/host-ar" "$JDK_ROOT/host-tools/ar"
cp "$ROOT/ports/openjdk/host-ranlib" "$JDK_ROOT/host-tools/ranlib"
chmod +x "$JDK_ROOT/host-tools/ar" "$JDK_ROOT/host-tools/ranlib"
if [ -x /opt/homebrew/opt/llvm/bin/llvm-nm ]; then
  ln -sfn /opt/homebrew/opt/llvm/bin/llvm-nm "$JDK_ROOT/host-tools/nm"
elif command -v llvm-nm >/dev/null 2>&1; then
  ln -sfn "$(command -v llvm-nm)" "$JDK_ROOT/host-tools/nm"
else
  echo "llvm-nm is required in $JDK_ROOT/host-tools/nm" >&2
  exit 1
fi

echo "OpenJDK sources: $JDK_ROOT/$SRC_NAME"
echo "Wrappers: $JDK_ROOT/davecc-daveos $JDK_ROOT/davecc-daveos++"
echo "Next: rebuild davecc, populate the sysroot, then configure. See AGENT_HANDOFF.md."
