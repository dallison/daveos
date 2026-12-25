#!/bin/sh
# Refresh Debian arm64 libwayland and headers. Requires Docker/Colima.
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
image=${LINUX_DYN_IMAGE:-debian:bookworm}

if ! docker info >/dev/null 2>&1; then
  echo "fetch.sh: docker is not running (start Colima or Docker)" >&2
  exit 1
fi

docker run --rm --platform linux/arm64 -v "$root:/out" "$image" bash -lc '
  set -eu
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq
  apt-get install -y -qq libwayland-bin >/dev/null
  cd /tmp
  apt-get download libwayland-client0 libwayland-server0 libwayland-cursor0 libwayland-dev
  mkdir -p /tmp/wl
  for d in *.deb; do
    mkdir -p /tmp/x
    ar x "$d"
    tar -xf data.tar.* -C /tmp/wl
    rm -rf /tmp/x debian-binary control.tar.* data.tar.*
  done
  cp -L /tmp/wl/usr/lib/aarch64-linux-gnu/libwayland-client.so.0.21.0 /out/lib/
  cp -L /tmp/wl/usr/lib/aarch64-linux-gnu/libwayland-server.so.0.21.0 /out/lib/
  cp -L /tmp/wl/usr/lib/aarch64-linux-gnu/libwayland-cursor.so.0.21.0 /out/lib/
  cp /tmp/wl/usr/include/wayland-*.h /out/include/
'
echo "refreshed user/wayland libs and headers"
