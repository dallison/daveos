"""Run from the repo root after packaging Java and building //:kernel //:rootfs_img."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, shell_image


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", action="store_true",
                        help="use the packaged javac instead of compiling on the host")
    args = parser.parse_args()
    source = Path("ports/openjdk/JavaSmoke.java")
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        if args.compiler:
            payload = source
            compile_step = "echo JAVA-COMPILE && /bin/javac /root/JavaSmoke.java &&"
        else:
            jdk = Path(os.environ.get("BOOT_JDK", "/opt/homebrew/opt/openjdk@21"))
            subprocess.run([jdk / "bin/javac", "--release", "21", "-d", tmp, source], check=True)
            payload = Path(tmp) / "JavaSmoke.class"
            compile_step = ""
        fs = shell_image(root, "/java-test.sh")
        try:
            install_path(fs, f"root/{payload.name}", payload.read_bytes())
            script = f"""\
exec >/dev/console 2>&1
/bin/java -version && {compile_step} /bin/java -cp /root JavaSmoke
echo "JAVA-STATUS=$? JAVA-TEST-END"
"""
            install_path(fs, "java-test.sh", script.encode(), 0o755)
            fs.finish(str(root))
        finally:
            fs.close()
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"JAVA-TEST-END",
                   extra_after=b"JAVA-COMPILE", extra_seconds=5)
    print(log)
    # A fatal VM error can still exit with status zero. Require the final
    # Java message as well as successful launcher shutdown.
    for marker in ("OpenJDK 64-Bit Zero VM", "Java smoke passed: 21.", "JAVA-STATUS=0"):
        if marker not in log:
            raise SystemExit(f"Java smoke missing: {marker}")
    if "fatal error" in log or "SIGSEGV" in log:
        raise SystemExit("VM fault during Java smoke")


if __name__ == "__main__":
    main()
