#!/bin/sh
# Copy Debian's prebuilt arm64 /usr/bin/cat. No shared libraries enter the repo.
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
image=${LINUX_DYN_IMAGE:-debian:bookworm}

if ! docker info >/dev/null 2>&1; then
  echo "fetch_cat.sh: docker is not running (start Colima or Docker)" >&2
  exit 1
fi

docker run --rm -v "$root:/src" -w /src "$image" bash -lc '
  set -eu
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq
  apt-get install -y -qq coreutils >/dev/null
  cp -L /usr/bin/cat /src/linux_cat
  chmod 755 /src/linux_cat
'
echo "wrote linux_cat from Debian coreutils"
