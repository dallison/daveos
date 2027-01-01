#!/usr/bin/env python3
"""Boot QEMU with a memory-hog child and verify the OOM killer recovers cleanly."""

from pathlib import Path
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, shell_image

GUEST = b"""\
exec >/dev/console 2>&1
/bin/oom_test
echo OOM-SCRIPT-DONE
"""


def main() -> int:
  oom_bin = Path("bazel-bin/user/bin/oom_test")
  if not oom_bin.exists():
    raise SystemExit("build //user/bin:oom_test first")

  with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp) / "root.img"
    dtb = Path(tmp) / "bootargs.dtb"
    fs = shell_image(root, "/oom-test.sh")
    try:
      install_path(fs, "oom-test.sh", GUEST, 0o755)
      install_path(fs, "bin/oom_test", oom_bin.read_bytes(), 0o755)
      fs.finish(str(root))
    finally:
      fs.close()
    log = boot(
        root,
        dtb,
        cache_mb=16,
        stop=b"OOM-SCRIPT-DONE",
        smmu_stage=None,
        ram_mb=512,
    )
    print(log)
    assert "OOM-TEST-PASS" in log, "oom_test did not pass"
    assert "oom: Out of memory: Killed process" in log, "missing OOM kill log"
    assert "page fault found no memory" in log, "missing no-victim kill log"
    assert "PANIC" not in log and "halting" not in log, "kernel panicked under OOM"
  return 0


if __name__ == "__main__":
  raise SystemExit(main())
