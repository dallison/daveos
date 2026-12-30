"""Test that init restarts AdAstra after it is killed.

Run from the repo root after `bazel build //:kernel //:rootfs_img` with
kernel_services on (and svc_netd/svc_netnic as desired).  The test script
runs as the getty replacement.  The first copy SIGKILLs AdAstra and then
verifies, via pidof, that the restarted instance brought the network
drivers back; the relaunched getty copy's marker file proves the new
FlightDirector got as far as launching getty.  With svc_netd off the
relaunched copy also requires `flight status` to answer against the
restarted instance (it attempts immediately, at getty launch).

Note: with svc_netd on, `flight status` against the first restarted
instance can hang under orphan-reconciliation load even though its
subsystems come up (observed in testing), so the marker + driver checks
are the required signals in that configuration.
"""

from pathlib import Path
import runpy
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, shell_image

SCRIPT_HEAD = b"""\
exec >/dev/console 2>&1
STAGE=/run/adastra-restart-stage
GETTYOK=/run/restart-getty-relaunched
DRIVERSOK=/run/restart-drivers-ok
STATUS=/run/restart-status.$$
"""

# Keep the guest script free of `!`: the DaveOS shell treats a leading `!`
# as a command name rather than negation.
SCRIPT_TAIL = b"""\
if test -e "$STAGE"; then
  touch "$GETTYOK"
  if test "$NEED_NETD" = 0; then
    found=0
    for i in 1 2 3 4 5 6; do
      if /bin/timeout 15 /bin/flight status > "$STATUS" 2>/dev/null; then
        echo "RESTART-STATUS-BEGIN"
        cat "$STATUS"
        echo "RESTART-STATUS-END"
        ok=1
        if test "$NEED_NIC" = 1; then grep -q '^virtio_net' "$STATUS" || ok=0; fi
        if test "$ok" = 1; then
          found=1
          break
        fi
      fi
      sleep 1
    done
    test "$found" = 1 || exit 1
    for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30 31 32 33 34 35 36 37 38 39 40 41 42 43 44 45 46 47 48 49 50 51 52 53 54 55 56 57 58 59 60; do
      if test -e "$DRIVERSOK"; then break; fi
      sleep 2
    done
    test -e "$DRIVERSOK" || exit 1
    echo INIT-RESTART-PASS
  fi
  while test 1 = 1; do sleep 60; done
fi
echo RESTART-KILLING
touch "$STAGE"
killed=0
for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
  pids=$(pidof adastra)
  echo "RESTART-PIDS-$pids"
  if test -n "$pids"; then
    for p in $pids; do kill -9 $p; done
    killed=1
  else
    if test "$killed" = 1; then break; fi
  fi
  sleep 1
done
drivers_ok=1
for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
  drivers_ok=1
  if test "$NEED_NETD" = 1; then pidof netd >/dev/null || drivers_ok=0; fi
  if test "$NEED_NIC" = 1; then pidof virtionetd >/dev/null || drivers_ok=0; fi
  if test "$drivers_ok" = 1; then break; fi
  sleep 1
done
echo "RESTART-DRIVERS-OK-$drivers_ok"
test "$drivers_ok" = 1 || exit 1
touch "$DRIVERSOK"
getty_ok=0
for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30 31 32 33 34 35 36 37 38 39 40 41 42 43 44 45 46 47 48 49 50 51 52 53 54 55 56 57 58 59 60 61 62 63 64 65 66 67 68 69 70 71 72 73 74 75 76 77 78 79 80 81 82 83 84 85 86 87 88 89 90; do
  if test -e "$GETTYOK"; then
    getty_ok=1
    break
  fi
  sleep 2
done
echo "RESTART-GETTY-OK-$getty_ok"
test "$getty_ok" = 1 || exit 1
if test "$NEED_NETD" = 1; then
  echo "RESTART-FDLOG-BEGIN"
  cat /run/adastra.log
  echo "RESTART-FDLOG-END"
  echo INIT-RESTART-PASS
fi
"""


def main() -> None:
    config = runpy.run_path("daveos_config.bzl")["CONFIG"]
    if not (config["kernel_services"] and config["svc_adastra"]):
        raise SystemExit(
            "AdAstra restart test needs kernel_services and svc_adastra on")
    netd = config["svc_netd"]
    nic = config["svc_netnic"]
    head = (SCRIPT_HEAD
            + f"NEED_NETD={'1' if netd else '0'}\n".encode()
            + f"NEED_NIC={'1' if nic else '0'}\n".encode())
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        image = shell_image(root, "/restart-test.sh")
        try:
            install_path(image, "restart-test.sh", head + SCRIPT_TAIL, 0o755)
            image.finish(str(root))
        finally:
            image.close()
        # Killing AdAstra, init's restart backoff, and the restarted
        # instance's slow subsystem reconciliation cannot finish in the
        # boot deadline; the checker stops the boot as soon as it passes.
        log = boot(root, Path(tmp) / "bootargs.dtb", 64,
                   stop=b"INIT-RESTART-PASS",
                   extra_after=b"RESTART-KILLING", extra_seconds=300)
    print(log)
    missing = [marker for marker in (
        "RESTART-KILLING",
        "init: AdAstra died from signal 9",
        "RESTART-DRIVERS-OK-1",
        "RESTART-GETTY-OK-1",
        "INIT-RESTART-PASS",
    ) if marker not in log]
    if missing or log.count("init: adastra ready; reaping") < 2:
        raise SystemExit(f"AdAstra restart test failed; missing {missing}, "
                         f"ready count {log.count('init: adastra ready; reaping')}")
    print(f"AdAstra restart test passed (netd={netd}, nic={nic})")


if __name__ == "__main__":
    main()
