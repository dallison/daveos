#!/bin/sh
# Copy Debian's prebuilt arm64 Chromium, its data files, recursive shared
# libraries, and a small font/fontconfig set. glibc itself stays out: DaveOS
# maps libc.so.6 onto libcdaveos.so.
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
image=${LINUX_DYN_IMAGE:-debian:bookworm}
out="$root/chromium"

if ! docker info >/dev/null 2>&1; then
  echo "fetch_chromium.sh: docker is not running (start Colima or Docker)" >&2
  exit 1
fi

rm -rf "$out"
mkdir -p "$out"

docker run --rm --platform linux/arm64 \
  -v "$out:/out" \
  -v "$root/collect_chromium_libs.py:/collect_chromium_libs.py:ro" \
  -w /out "$image" bash -lc '
  set -eu
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq
  apt-get install -y -qq \
      chromium chromium-common \
      fonts-liberation fonts-dejavu-core fontconfig \
      dbus \
      binutils python3 >/dev/null

  mkdir -p /out/usr/lib/chromium /out/usr/bin /out/lib /out/usr/share/fonts \
           /out/etc/fonts /out/usr/share/chromium /out/meta

  cp -a /usr/lib/chromium/. /out/usr/lib/chromium/
  if [ -e /usr/bin/chromium ]; then
    cp -a /usr/bin/chromium /out/usr/bin/chromium
  fi
  if [ -d /etc/chromium.d ]; then
    mkdir -p /out/etc/chromium.d
    cp -a /etc/chromium.d/. /out/etc/chromium.d/
  fi
  if [ -d /usr/share/chromium ]; then
    cp -a /usr/share/chromium/. /out/usr/share/chromium/
  fi

  python3 /collect_chromium_libs.py

  if [ -d /usr/share/fonts/truetype/liberation ]; then
    mkdir -p /out/usr/share/fonts/truetype/liberation
    cp -a /usr/share/fonts/truetype/liberation/. /out/usr/share/fonts/truetype/liberation/
  fi
  if [ -d /usr/share/fonts/truetype/dejavu ]; then
    mkdir -p /out/usr/share/fonts/truetype/dejavu
    cp -a /usr/share/fonts/truetype/dejavu/. /out/usr/share/fonts/truetype/dejavu/
  fi
  if [ -d /etc/fonts ]; then
    cp -a /etc/fonts/. /out/etc/fonts/
  fi
  if [ -d /usr/share/fontconfig ]; then
    mkdir -p /out/usr/share/fontconfig
    cp -a /usr/share/fontconfig/. /out/usr/share/fontconfig/
  fi

  {
    echo "=== chromium NEEDED ==="
    readelf -d /usr/lib/chromium/chromium | grep NEEDED || true
    echo "=== recursive libs ==="
    ls -1 /out/lib
    echo "=== versions ==="
    readelf -V /usr/lib/chromium/chromium | grep -E "Name: (GLIBC_|GLIBCXX_|CXXABI_|GCC_)" | sort -u || true
  } > /out/meta/manifest.txt

  du -sh /out /out/usr/lib/chromium /out/lib
'

mkdir -p "$out/etc/chromium.d" "$out/usr/share/chromium"
cat > "$out/etc/chromium.d/daveos-flags" <<'EOF'
# DaveOS first-bring-up flags: no sandbox, software compositing, X11 Ozone.
export CHROMIUM_FLAGS="$CHROMIUM_FLAGS --no-sandbox --disable-gpu --ozone-platform=x11 --disable-dev-shm-usage --user-data-dir=/tmp/chromium"
EOF

cat > "$out/usr/share/chromium/daveos.html" <<'EOF'
<!DOCTYPE html>
<html>
<head><meta charset="utf-8"><title>DaveOS Chromium</title></head>
<body>
<h1>DaveOS Chromium</h1>
<p>If you can read this, the prebuilt Chromium binary painted a local page.</p>
</body>
</html>
EOF

# Debian's /usr/bin/chromium is a bash script that DaveOS /bin/sh cannot run.
cat > "$out/usr/bin/chromium" <<'EOF'
#!/bin/bash
exec /usr/lib/chromium/chromium \
  --no-sandbox --disable-gpu --ozone-platform=x11 \
  --disable-dev-shm-usage --user-data-dir=/tmp/chromium \
  "$@"
EOF
chmod +x "$out/usr/bin/chromium"

echo "wrote Chromium tree under $out"
du -sh "$out" "$out/usr/lib/chromium" "$out/lib"
