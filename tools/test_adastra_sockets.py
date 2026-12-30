"""Test that AdAstra talks over Unix sockets, not TCP, in a disposable image.

Run from the repo root after `bazel build //:kernel //:rootfs_img`.  Build
with kernel_services and svc_netd on, and svc_bootstrapd off, to also check
that flight works while netd owns the AF_INET sockets, including after netd
has been stopped.
"""

from pathlib import Path
import runpy
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, shell_image

SCRIPT = b"""\
exec >/dev/console 2>&1
/bin/flight status || exit 1
echo SOCKETS-UNIX-OK
# Bounded, as connecting to a closed port can hang.
if /bin/timeout 2 /bin/flight --hostname=127.0.0.1 status; then
  echo SOCKETS-TCP-OPEN
fi
echo SOCKETS-TCP-CHECKED
"""

NETD = b"""\
/bin/flight stop netd || exit 1
/bin/flight status || exit 1
echo SOCKETS-NETD-OK
"""

DONE = b"echo SOCKETS-PASS\n"


def main() -> None:
    config = runpy.run_path("daveos_config.bzl")["CONFIG"]
    # bootstrapd takes netd's Flight Director config away.
    netd = (config["kernel_services"] and config["svc_netd"]
            and not config["svc_bootstrapd"])
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        image = shell_image(root, "/sockets-test.sh")
        try:
            install_path(image, "sockets-test.sh",
                         SCRIPT + (NETD if netd else b"") + DONE, 0o755)
            image.finish(str(root))
        finally:
            image.close()
        # The TCP check can use all of its 2 second limit.
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"SOCKETS-PASS",
                   extra_after=b"SOCKETS-UNIX-OK", extra_seconds=8)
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
