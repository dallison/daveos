"""Test the packaged Flight YAML graphs and AdAstra's Unix socket transport.

Run from the repo root after `bazel build //:kernel //:rootfs_img`.  Build
with kernel_services and svc_netd on to also check that Flight works both
while netd owns the network stack and after net_services is stopped.
"""

from pathlib import Path
import runpy
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, shell_image

START = b"""\
exec >/dev/console 2>&1
"""

NETD_READY = b"""\
# getty starts independently of net_services. Wait for drvd's readiness
# notification so a missing TCP stack cannot make the closed-port test pass.
online=0
for i in 1 2 3 4 5 6 7 8; do
  if /bin/flight status > /run/sockets-status; then
    if grep -q '^net_services.*online .*online ' /run/sockets-status; then
      online=1
      break
    fi
  fi
  sleep 1
done
test "$online" = 1 || exit 1
pidof netd || exit 1
"""

SCRIPT = b"""\
/bin/flight status || exit 1
echo SOCKETS-UNIX-OK
# Bounded, as connecting to a closed port can hang.
if /bin/timeout 2 /bin/flight --hostname=127.0.0.1 status; then
  echo SOCKETS-TCP-OPEN
fi
echo SOCKETS-TCP-CHECKED
"""

NETD = b"""\
# net_services stays up until everything that depends on it has stopped.
for s in telnetd ftpd network sshd; do /bin/flight stop $s; done
/bin/flight stop net_services || exit 1
for i in 1 2 3 4 5 6 7 8; do
  if pidof netd >/dev/null; then sleep 1; else break; fi
done
if pidof netd; then exit 1; fi
/bin/flight status || exit 1
echo SOCKETS-NETD-OK
"""

DONE = b"echo SOCKETS-PASS\n"


def main() -> None:
    cfg = runpy.run_path("daveos_config.bzl")["cfg"]
    if not cfg("svc_adastra"):
        raise SystemExit("AdAstra socket test needs svc_adastra on")
    netd = cfg("kernel_services") and cfg("svc_netd")
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        image = shell_image(root, "/sockets-test.sh")
        try:
            # Flight also accepts textprotos, so successful startup alone
            # wouldn't catch an image that still shipped the old configs.
            graphs = {path for path, _, _ in image.walk() if path.startswith("etc/flight/")}
            required = {"etc/flight/localhost.yaml", "etc/flight/net_services.yaml"}
            if not required <= graphs or any(not path.endswith(".yaml") for path in graphs):
                raise SystemExit(f"unexpected Flight configuration: {sorted(graphs)}")
            checks = NETD_READY + SCRIPT + NETD if netd else SCRIPT
            install_path(image, "sockets-test.sh", START + checks + DONE, 0o755)
            image.finish(str(root))
        finally:
            image.close()
        # The TCP check can use all of its 2 second limit, and stopping
        # the network subsystems can take several more.
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"SOCKETS-PASS",
                   extra_after=b"SOCKETS-UNIX-OK", extra_seconds=15)
    print(log)
    expected = ["init: adastra ready", "SOCKETS-UNIX-OK", "SOCKETS-TCP-CHECKED",
                "SOCKETS-PASS"]
    if netd:
        expected.append("SOCKETS-NETD-OK")
    missing = [marker for marker in expected if marker not in log]
    bad = [marker for marker in ("SOCKETS-TCP-OPEN", "kernel sync exception",
                                 "fault: pid") if marker in log]
    if missing or bad:
        raise SystemExit(f"AdAstra socket test failed; missing {missing}, "
                         f"unexpected {bad}")
    print(f"AdAstra socket test passed ({'with' if netd else 'without'} netd)")


if __name__ == "__main__":
    main()
