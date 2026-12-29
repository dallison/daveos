"""Test bootstrapd supervision in disposable QEMU images.

Needs a build of //:kernel and //:rootfs_img (bootstrapd is a core ELF,
installed at /sbin/bootstrapd by the rootfs genrule):

  bazel build //:kernel //:rootfs_img

Run from the repository root with python3 tools/test_bootstrapd.py.
First boots as a hand-run supervisor (restart limit, recovery console),
then as pid 1 via the daveos.bootstrapd bootarg, supervising the real
init and reaping an adopted orphan.
"""

from pathlib import Path
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, shell_image

SUPERVISOR = b"""\
exec >/dev/console 2>&1
exec /bin/bash /bootstrapd-supervisor.sh
"""

# Bash for $! job control; DaveOS sh does not expand it.
SUPERVISOR_BASH = b"""\
set -e
sleep 1
echo status > /tmp/cmds
echo restart flaky >> /tmp/cmds
echo stop long >> /tmp/cmds
echo status >> /tmp/cmds
/sbin/bootstrapd --recovery-console --restart-limit=3 \\
  --service=flaky,/bin/sleep,0 --service=long,/bin/sleep,30 \\
  < /tmp/cmds > /run/bootstrapd.log 2>&1 &
bpid=$!
sleep 7
kill -TERM $bpid
wait $bpid || true
cat /run/bootstrapd.log
grep -q 'flaky restart limit (3 in 60s) reached' /run/bootstrapd.log
grep -q 'service long state=stopped' /run/bootstrapd.log
grep -q 'recovery console EOF' /run/bootstrapd.log
echo BOOTSTRAPD-SUPERVISOR-PASS
"""

PID1 = b"""\
exec >/dev/console 2>&1
sleep 1
/bin/sh /orphan.sh
sleep 2
echo BOOTSTRAPD-PID1-PASS
"""

ORPHAN = b"""\
sleep 0.2 &
"""

FAIL_MARKERS = ("kernel sync exception", "fault: pid")


def run(script: bytes, pid1: bool) -> str:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        image = shell_image(root, "/bootstrapd-test.sh")
        try:
            install_path(image, "bootstrapd-test.sh", script, 0o755)
            install_path(image, "bootstrapd-supervisor.sh", SUPERVISOR_BASH, 0o755)
            install_path(image, "orphan.sh", ORPHAN, 0o755)
            image.finish(str(root))
        finally:
            image.close()
        if pid1:
            log = boot(root, Path(tmp) / "bootargs.dtb", 64,
                       stop=b"BOOTSTRAPD-PID1-PASS",
                       extra_after=b"init: adastra ready", extra_seconds=10,
                       extra_bootargs="daveos.bootstrapd")
        else:
            log = boot(root, Path(tmp) / "bootargs.dtb", 64,
                       stop=b"BOOTSTRAPD-SUPERVISOR-PASS",
                       extra_after=b"bootstrapd: service",
                       extra_seconds=15)
    print(log)
    return log


def check_supervisor() -> None:
    log = run(SUPERVISOR, pid1=False)
    if "BOOTSTRAPD-SUPERVISOR-PASS" not in log or any(
            marker in log for marker in FAIL_MARKERS):
        raise SystemExit("bootstrapd supervisor test failed")


def check_pid1() -> None:
    log = run(PID1, pid1=True)
    ok = ("BOOTSTRAPD-PID1-PASS" in log and "proc 1 (bootstrapd)" in log
          and "init: adastra ready" in log and "reaped orphan" in log
          and "bootstrapd exited" not in log
          and not any(marker in log for marker in FAIL_MARKERS))
    if not ok:
        raise SystemExit("bootstrapd pid1 test failed")


if __name__ == "__main__":
    check_supervisor()
    check_pid1()
