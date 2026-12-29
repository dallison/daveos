#!/bin/bash
if (( EUID == 0 )); then
  echo 'Chromium requires a non-root desktop. Sign in as dallison and run:' >&2
  echo '  chromium file:///usr/share/chromium/daveos.html' >&2
  exit 1
fi

umask 077
profile="${HOME:?Chromium requires a home directory}/.config/chromium"
/bin/mkdir -p -m 700 "$profile" || exit 1
export DISPLAY="${DISPLAY:-:0}"
export DBUS_SYSTEM_BUS_ADDRESS="${DBUS_SYSTEM_BUS_ADDRESS:-unix:path=/run/dbus/system_bus_socket}"
export DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/$EUID/bus}"
exec /usr/lib/chromium/chromium \
  --disable-gpu --ozone-platform=x11 --disable-dev-shm-usage \
  --user-data-dir="$profile" --window-size=800,600 \
  "$@"
