# D-Bus on DaveOS

The `kmod_dbus` option packages `/lib/modules/dbus.ko`. With `svc_dbus`
and `pkg_chromium`, Flight loads the module before starting `/bin/davebusd`.
The adapter loads the Debian `libdbus-1.so.3` wire codec from the Chromium
runtime. It does **not** start `dbus-daemon` or require a patched Chromium.

Use `chromium file:///usr/share/chromium/daveos.html` after logging in as
`dallison` on HDMI. The wrapper defaults `DBUS_SYSTEM_BUS_ADDRESS` to
`unix:path=/run/dbus/system_bus_socket` and `DBUS_SESSION_BUS_ADDRESS` to
`unix:path=/run/user/$EUID/bus`. Explicit addresses take precedence.
The launcher requires a non-root desktop and leaves Chromium's namespace and
seccomp sandboxes enabled. Enter `chrome://sandbox` to check their status.

## How it works

* The adapter accepts ordinary AF_UNIX streams on Subspace-backed sockets.
  It checks `AUTH EXTERNAL` against the effective credentials captured at
  connect, not a PID lookup. The system bus allows only root to own service
  names. Each session bus admits only its UID. The default image starts
  sessions for root and the desktop account; account changes require restart.
* Each open of the root-only `/dev/dbusbroker` creates an independent bus.
  The versioned `broker::Call` ioctl carries only bounded metadata. The
  module tracks IDs, name queues, signal predicates and recipients; the
  adapter replaces supplied sender names, forwards payloads and generates
  ownership notifications. A handle pins the module until the last close.
* Limits: eight bus domains including the system bus, 32 peers, 64 owned
  names and 128 signal subscriptions per bus. Frames are limited to 1 MiB
  and each peer has at most 2 MiB queued for delivery. Excessively slow
  readers are disconnected. Each bus gets a new GUID on restart;
  `/etc/machine-id` is generated once per installation.
* This is a Chromium-oriented subset, not a general Linux policy engine.
  Match rules support quoted signal type, sender, interface, member, path
  or path namespace, and first string argument or namespace. Unsupported
  rules are rejected. There is no activation, monitoring or descriptor
  forwarding. `NEGOTIATE_UNIX_FD` gets `ERROR`; clients can continue with
  `BEGIN`. Absent services return `org.freedesktop.DBus.Error.ServiceUnknown`.

## Regression checks

Build `//:kernel //:rootfs_img` with DaveCC, then run
`python3 tools/test_dbus.py` on Apple Silicon. This boots two disposable
Flight-enabled images: one with normal startup, one with D-Bus autostart
disabled to test duplicate startup, crash recovery, stable machine identity,
clean shutdown and module reload. On either QEMU or Pi 4, run as root:

```sh
lsmod
dbus_probe
dbus_probe --edge
/bin/demo/posix267_demo
```

The first probe uses independent stock libdbus connections to test names,
isolation, filtered `NameOwnerChanged` notifications, application signals,
method calls and disconnects. `--edge` tests rejected
credentials, malformed frames, slow clients and queued name transfer.
`rmmod dbus` must fail while the adapter is running. With Flight supervision
disabled for this service, stop the adapter, unload and reload the module,
run `davebusd --trace` on a console, and repeat the probes. The trace logs
bus and method names, not message bodies.

For comparison only, on a disposable guest with the DaveOS service stopped,
run the packaged Debian `dbus-daemon` on private sockets using an EXTERNAL
test policy. `dbus_probe --monitor unix:path=...` requires a reference bus
that permits monitoring; it is not enabled on DaveOS buses.

The reference and DaveOS runs both showed `Hello`, `AddMatch`,
`NameHasOwner` and `ListActivatableNames`. Chromium probed login1, BlueZ,
UPower, accessibility, GNOME session management, portals and screen savers.
These services are not supplied by the broker. The first Blink font log
appeared about 18–19 seconds after the first udev warning with either bus,
versus about 19 seconds without buses. This is a startup comparison, not a
precise paint measurement.

With normal QEMU networking, the packaged local page rendered, and moving
the window, typing in the address bar and opening the menu worked. A tall
local page also scrolled with the wheel and Page Down. The UPower
`ServiceUnknown` reply is expected. The headless Flight startup test passed,
but on some HDMI runs `flight status` waited for a TCP response even after
`dbus_probe` passed. This also occurred with the D-Bus service disabled.

Pi 4 HDMI0 verification is pending. After flashing `bazel-bin/daveos-rpi4.img`,
run the guest checks above and repeat the interactive checks. Use a page
taller than the window for scrolling; the packaged test page fits on screen.
