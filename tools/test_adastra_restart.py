"""Test that init restarts AdAstra, and its services, after it is killed.

Run from the repo root after `bazel build //:kernel //:rootfs_img` with
kernel_services and svc_adastra on.  Flight starts netd if svc_netd is on.
The test script replaces getty.  Its first copy
SIGKILLs AdAstra, and init must then stop it along with every other service.
The copy started by the
new AdAstra checks that no old service is left, that a login session under
the old getty was hung up, that the network drivers are back and that
`flight status` answers.  With netd on it also kills netd alone and requires
telnetd and sshd to be replaced rather than spin on a dead listener.
"""

from pathlib import Path
import runpy
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, shell_image

SCRIPT_HEAD = b"""\
exec >/dev/console 2>&1
STAGE=/run/adastra-restart-stage
LOGIN=/run/restart-login-pid
OLD=/run/restart-old-pids
STATUS=/run/restart-status
"""

# Stands in for a login shell under a real getty.
LOGIN = b"""\
#!/bin/sh
echo $$ > /run/restart-login-pid
while test 1 = 1; do sleep 1; done
"""

# Keep the guest script free of `!`: the DaveOS shell treats a leading `!`
# as a command name rather than negation.
SCRIPT_TAIL = b"""\
USB="xhcid usbd usbhidd usbstoraged"
SERVICES="syslogd sshd telnetd ftpd netd virtionetd $USB loopd virtioinputd"
if test -e "$STAGE"; then
  echo RESTART-GETTY-OK
  old_ok=1
  for p in $(cat "$OLD") $(cat "$LOGIN"); do
    if kill -0 $p 2>/dev/null; then
      echo "RESTART-LEFTOVER-$p $(cat /proc/$p/comm)"
      old_ok=0
    fi
  done
  echo "RESTART-OLD-GONE-$old_ok"
  status_ok=0
  for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
    if /bin/timeout 5 /bin/flight status > "$STATUS" 2>/dev/null; then
      # Colour codes sit between the columns.  Both states must be online.
      if grep -q '^net_services.*online .*online ' "$STATUS"; then
        status_ok=1
        break
      fi
    fi
    sleep 1
  done
  cat "$STATUS"
  echo "RESTART-STATUS-OK-$status_ok"
  # Modules are still loaded, and must not leave a subsystem broken.
  sleep 3
  /bin/flight status > "$STATUS"
  broken=0
  if grep broken "$STATUS"; then broken=1; fi
  echo "RESTART-BROKEN-$broken"
  drivers_ok=1
  if test "$NEED_NETD" = 1; then pidof netd >/dev/null || drivers_ok=0; fi
  if test "$NEED_NIC" = 1; then pidof virtionetd >/dev/null || drivers_ok=0; fi
  if test "$NEED_USB" = 1; then
    for d in $USB; do pidof $d >/dev/null || drivers_ok=0; done
  fi
  if test "$NEED_LOOP" = 1; then pidof loopd >/dev/null || drivers_ok=0; fi
  if test "$NEED_INPUT" = 1; then pidof virtioinputd >/dev/null || drivers_ok=0; fi
  echo "RESTART-DRIVERS-OK-$drivers_ok"
  if test "$CHECK_NETD_CRASH" = 1; then
    netd=$(pidof netd)
    telnetd=$(pidof telnetd)
    sshd=$(pidof sshd)
    test -n "$netd" || exit 1
    test -n "$telnetd" || exit 1
    test -n "$sshd" || exit 1
    kill -9 "$netd" || exit 1
    crash_ok=0
    for i in 1 2 3 4 5 6 7 8 9 10; do
      sleep 1
      crash_ok=1
      pidof -q -o "$netd" netd || crash_ok=0
      for d in telnetd sshd; do
        after=$(pidof $d)
        if test -z "$after"; then crash_ok=0; fi
        if test "$after" = "$telnetd"; then crash_ok=0; fi
        if test "$after" = "$sshd"; then crash_ok=0; fi
      done
      if test "$crash_ok" = 1; then break; fi
    done
    if test "$crash_ok" = 0; then
      echo "RESTART-PIDS netd $netd -> $(pidof netd), telnetd $telnetd -> $(pidof telnetd), sshd $sshd -> $(pidof sshd)"
      /bin/timeout 5 /bin/flight status
    fi
    echo "RESTART-NETD-CRASH-OK-$crash_ok"
  fi
  echo RESTART-CHECKS-DONE
  while test 1 = 1; do sleep 60; done
fi
/sbin/getty /dev/null /restart-login.sh &
for i in 1 2 3 4 5 6 7 8 9 10; do
  if test -s "$LOGIN"; then break; fi
  sleep 1
done
# No USB controller or virtio input here. Idle drivers must not respawn.
echo 'RESTART-IDLE-CHECK login: '
for i in 1 2 3 4; do
  ready=1
  if test "$NEED_USB" = 1; then
    for d in $USB; do pidof $d > "/run/idle-$d" || ready=0; done
  fi
  if test "$NEED_INPUT" = 1; then input=$(pidof virtioinputd); test -n "$input" || ready=0; fi
  if test "$ready" = 1; then break; fi
  sleep 1
done
test "$ready" = 1 || exit 1
sleep 3
if test "$NEED_USB" = 1; then
  for d in $USB; do test "$(pidof $d)" = "$(cat /run/idle-$d)" || exit 1; done
fi
if test "$NEED_INPUT" = 1; then
  test "$(pidof virtioinputd)" = "$input" || exit 1
fi
for s in $SERVICES; do pidof $s >> "$OLD"; done
echo "RESTART-OLD-PIDS $(cat $OLD)"
test -s "$OLD" || exit 1
echo RESTART-KILLING
touch "$STAGE"
kill -9 $(pidof adastra)
while test 1 = 1; do sleep 60; done
"""


def main() -> None:
    cfg = runpy.run_path("daveos_config.bzl")["cfg"]
    if not (cfg("kernel_services") and cfg("svc_adastra")):
        raise SystemExit(
            "AdAstra restart test needs kernel_services and svc_adastra on")
    netd = cfg("svc_netd")
    nic = cfg("svc_netnic")
    usb = cfg("kernel_usb_xhci")
    loop = cfg("kernel_loop") and not cfg("kernel_safety")
    check_crash = netd and cfg("kernel_tcp") and cfg("svc_telnetd") and cfg("svc_sshd")
    head = (SCRIPT_HEAD
            + f"NEED_NETD={'1' if netd else '0'}\n".encode()
            + f"NEED_NIC={'1' if nic else '0'}\n".encode()
            + f"NEED_USB={'1' if usb else '0'}\n".encode()
            + f"NEED_LOOP={'1' if loop else '0'}\n".encode()
            + f"NEED_INPUT={'0' if cfg('kernel_safety') else '1'}\n".encode()
            + f"CHECK_NETD_CRASH={'1' if check_crash else '0'}\n".encode())
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        image = shell_image(root, "/restart-test.sh")
        try:
            install_path(image, "restart-test.sh", head + SCRIPT_TAIL, 0o755)
            install_path(image, "restart-login.sh", LOGIN, 0o755)
            image.finish(str(root))
        finally:
            image.close()
        # Service cleanup, init's 2 s backoff and the crash check cannot
        # finish in the boot deadline; the boot stops at the last marker.
        # Safety runs under TCG, where guest work takes far longer.
        log = boot(root, Path(tmp) / "bootargs.dtb", 64,
                   stop=b"RESTART-CHECKS-DONE",
                   extra_after=b"RESTART-IDLE-CHECK",
                   extra_seconds=240 if cfg("kernel_safety") else 30)
    print(log)
    expected = [
        "RESTART-KILLING",
        "init: AdAstra died from signal 9",
        "RESTART-GETTY-OK",
        "RESTART-OLD-GONE-1",
        "RESTART-STATUS-OK-1",
        "RESTART-BROKEN-0",
        "RESTART-DRIVERS-OK-1",
        "RESTART-CHECKS-DONE",
    ]
    if check_crash:
        expected.append("RESTART-NETD-CRASH-OK-1")
    missing = [marker for marker in expected if marker not in log]
    if missing or log.count("init: adastra ready; reaping") < 2:
        raise SystemExit(f"AdAstra restart test failed; missing {missing}, "
                         f"ready count {log.count('init: adastra ready; reaping')}")
    print(f"AdAstra restart test passed (netd={netd}, nic={nic})")


if __name__ == "__main__":
    main()
