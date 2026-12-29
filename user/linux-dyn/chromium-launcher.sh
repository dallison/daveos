#!/bin/bash
# DaveOS first bring-up: local pages only. The Linux multi-process IPC
# handshake still times out. /bin/chromium runs the unmodified ELF directly.
export DISPLAY="${DISPLAY:-:0}"
export DBUS_SYSTEM_BUS_ADDRESS="${DBUS_SYSTEM_BUS_ADDRESS:-unix:path=/run/dbus/system_bus_socket}"
export DBUS_SESSION_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-unix:path=/run/user/$EUID/bus}"
exec /usr/lib/chromium/chromium \
  --no-sandbox --disable-gpu --ozone-platform=x11 \
  --disable-dev-shm-usage --user-data-dir=/tmp/chromium \
  --single-process --no-zygote --window-size=800,600 \
  "$@"
