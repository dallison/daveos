#!/bin/sh
# Copy Debian's prebuilt arm64 bash, libtinfo, and a small terminfo set.
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
image=${LINUX_DYN_IMAGE:-debian:bookworm}

if ! docker info >/dev/null 2>&1; then
  echo "fetch_bash.sh: docker is not running (start Colima or Docker)" >&2
  exit 1
fi

docker run --rm -v "$root:/src" -w /src "$image" bash -lc '
  set -eu
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq
  apt-get install -y -qq bash libtinfo6 ncurses-base >/dev/null
  cp -L /bin/bash /src/bash
  chmod 755 /src/bash
  cp -L /lib/aarch64-linux-gnu/libtinfo.so.6 /src/libtinfo.so.6
  chmod 644 /src/libtinfo.so.6
  rm -rf /src/terminfo
  mkdir -p /src/terminfo
  for name in \
      a/ansi c/cons25 c/cons25-debian c/cygwin d/dumb \
      E/Eterm E/Eterm-color h/hurd l/linux \
      m/mach m/mach-bold m/mach-color m/mach-gnu m/mach-gnu-color \
      p/pcansi r/rxvt r/rxvt-basic r/rxvt-m r/rxvt-unicode r/rxvt-unicode-256color \
      s/screen s/screen-256color s/screen-256color-bce s/screen-bce s/screen-s \
      s/screen-w s/screen.xterm-256color s/sun t/tmux t/tmux-256color \
      v/vt52 v/vt100 v/vt102 v/vt220 w/wsvt25 w/wsvt25m \
      x/xterm x/xterm-256color x/xterm-color x/xterm-debian x/xterm-mono \
      x/xterm-r5 x/xterm-r6 x/xterm-vt220 x/xterm-xfree86
  do
    src=""
    for dir in /lib/terminfo /usr/share/terminfo /etc/terminfo; do
      if [ -f "$dir/$name" ]; then
        src="$dir/$name"
        break
      fi
    done
    if [ -z "$src" ]; then
      echo "missing terminfo $name" >&2
      exit 1
    fi
    mkdir -p "/src/terminfo/$(dirname "$name")"
    cp -L "$src" "/src/terminfo/$name"
  done
'
echo "wrote bash, libtinfo.so.6, and terminfo from Debian"
