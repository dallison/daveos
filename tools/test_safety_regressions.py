#!/usr/bin/env python3
"""Boot QEMU (2 CPUs) and run the C1-C5 memory-overwrite regression tests."""

from pathlib import Path
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, shell_image

GUEST = b"""\
exec >/dev/console 2>&1
/bin/safety_test
echo SAFETY-SCRIPT-DONE
"""


def main() -> int:
  test_bin = Path("bazel-bin/user/bin/safety_test")
  if not test_bin.exists():
    raise SystemExit("build //user/bin:safety_test first")
  ko = Path("bazel-bin/kernel/modules/usb_storage/usb_storage.ko")
  if not ko.exists():
    raise SystemExit("build //kernel/modules/usb_storage:usb_storage_ko first")

  with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp) / "root.img"
    dtb = Path(tmp) / "bootargs.dtb"
    usb = Path(tmp) / "usb.img"
    with open(usb, "wb") as f:
      f.seek(32 * 1024 * 1024 - 1)
      f.write(b"\0")
    fs = shell_image(root, "/safety-test.sh")
    try:
      install_path(fs, "safety-test.sh", GUEST, 0o755)
      install_path(fs, "bin/safety_test", test_bin.read_bytes(), 0o755)
      install_path(fs, "lib/modules/usb_storage.ko", ko.read_bytes(), 0o644)
      fs.finish(str(root))
    finally:
      fs.close()
    log = boot(
        root,
        dtb,
        cache_mb=16,
        stop=b"SAFETY-SCRIPT-DONE",
        smmu_stage=None,
        ram_mb=1024,
        extra_qemu_args=[
            "-device", "qemu-xhci",
            "-drive", f"if=none,file={usb},format=raw,id=usb0",
            "-device", "usb-storage,drive=usb0,removable=true",
        ],
    )
    print(log)
    for tag in ("C1: ok", "C2: ok", "C3: ok", "C4: ok", "C5: ok",
                "H1: ok", "H2: ok", "H3: ok", "M2: ok", "SAFETY-TEST-PASS"):
      assert tag in log, f"missing {tag}"
    assert "M4: ok" in log or "M4: skipped" in log, "missing M4 result"
    assert "PANIC" not in log and "halting" not in log, "kernel panicked"
    assert "contract_assert" not in log, "kernel contract_assert failed"
  return 0


if __name__ == "__main__":
  raise SystemExit(main())
