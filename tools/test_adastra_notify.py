"""Check Flight startup with the real getty and the shipped service graphs.

Run after building //:kernel //:rootfs_img //user/lib/adastra:notify_test.
"""

import json
from pathlib import Path
import re
import subprocess
import tempfile

from mkext4 import Ext4Image, install_path
from test_exec_startup import boot


def prepare(root: Path) -> None:
    subprocess.run(["cp", "-c", "bazel-bin/rootfs.img", root], check=True)
    root.chmod(0o600)
    image = Ext4Image.open(str(root))
    try:
        deps = []
        for path, ino, _ in image.walk():
            if not path.startswith("etc/flight/") or not path.endswith(".yaml"):
                continue
            graph = image.read_file(ino)[0].decode()
            # Shipped autostarts are singleton lists. Check the actual image,
            # including generated drvd graphs and optional daemons.
            match = re.search(r'^autostart: \["?(\w+)"?\]', graph, re.M)
            if not match:
                continue
            deps.append(match[1])
            for process in re.split(r"^      - name:", graph, flags=re.M)[1:]:
                if "oneshot: true" not in process and "notify: true" not in process:
                    raise SystemExit(f"missing startup notification in {path}: {process}")
        if not {"getty", "syslogd", "network"} <= set(deps):
            raise SystemExit(f"expected AdAstra network image, got {deps}")
        # Flight can only launch this check after receiving all startup words.
        graph = f"""\
subsystem:
  - name: notify_check
    static_process:
      - name: notify_check
        executable: /bin/sh
        options:
          args: ["/notify-check.sh"]
          notify: false
        stdin: {{ where: CLOSE }}
        stdout: {{ where: CLOSE }}
        stderr: {{ where: CLOSE }}
    dep: {json.dumps(sorted(deps))}
interface: [notify_check]
autostart: [notify_check]
"""
        install_path(image, "etc/flight/notify_check.yaml", graph.encode())
        install_path(image, "notify-check.sh", b"""\
exec >/dev/console 2>&1
echo NOTIFY-GRAPH-READY
/notify_test && echo NOTIFY-TEST-PASS
echo NOTIFY-TEST-END
sleep 60
""")
        binary = Path("bazel-bin/user/lib/adastra/notify_test")
        install_path(image, "notify_test", binary.read_bytes(), 0o755)
        image.finish(str(root))
    finally:
        image.close()


if __name__ == "__main__":
    for display in (False, True):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "root.img"
            prepare(root)
            log = boot(root, Path(tmp) / "bootargs.dtb", 64,
                       stop=b"NOTIFY-TEST-END", also_wait_for=b"login: ",
                       extra_bootargs="daveos.hdmi=1" if display else "")
            print(log)
            if "NOTIFY-TEST-PASS" not in log or "login: " not in log:
                raise SystemExit(f"Flight startup failed (display={display})")
