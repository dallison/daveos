#!/bin/sh
# Copy Debian's prebuilt arm64 /usr/bin/ico.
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
  apt-get install -y -qq x11-apps >/dev/null
  cp -L /usr/bin/ico /out/ico
  chmod 755 /out/ico
'
echo "wrote ico from Debian x11-apps"
