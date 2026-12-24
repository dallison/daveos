#!/bin/sh
# Rebuild the prebuilt AArch64 Linux test executables with stock gcc.
# Copies only the linked programs; no shared libraries enter the repo.
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
image=${LINUX_DYN_IMAGE:-debian:bookworm}

if ! docker info >/dev/null 2>&1; then
  echo "build.sh: docker is not running (start Colima or Docker)" >&2
  exit 1
fi

docker run --rm -v "$root:/src" -w /src "$image" bash -lc '
  set -eu
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq
  apt-get install -y -qq gcc >/dev/null
  gcc -fPIE -pie -o linux_hello_pie hello_pie.c
  gcc -fno-PIE -no-pie -o linux_hello_nopie hello_nopie.c
  gcc -fPIE -pie -o linux_dirent_sig dirent_sig.c
  gcc -fPIE -pie -O2 -pthread -o linux_threads threads.c
  chmod 755 linux_hello_pie linux_hello_nopie linux_dirent_sig linux_threads
'
echo "wrote linux_hello_pie, linux_hello_nopie, linux_dirent_sig, and linux_threads"
