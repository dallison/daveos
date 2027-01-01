"""Compare cold, repeat and eager Flight launches with two kernel ext4 cache sizes.

Run from the repo root after `bazel build //:kernel //:rootfs_img`.
"""

import json
import os
from pathlib import Path
import re
import runpy
import select
import subprocess
import tempfile
import time
from typing import Callable, Optional

from mkext4 import Ext4Image, install_path


def replace_flight_field(graph: str, field: str, expected: str, yaml_value: str) -> str:
    """Replace a scalar or one-item YAML list in a Flight test image."""
    item = rf"""["']?{re.escape(expected)}["']?"""
    pattern = rf"^( *{field}:) *(?:{item}|\[ *{item} *\]|\n *- +{item}) *(?:#.*)?$"
    graph, count = re.subn(pattern, lambda m: f"{m[1]} {yaml_value}", graph, flags=re.M)
    if count != 1:
        raise ValueError(f"expected one Flight field {field} containing {expected}")
    return graph


def require_ext4d() -> None:
    """Exit unless this build runs ext4 in userspace."""
    cfg = runpy.run_path("daveos_config.bzl")["cfg"]
    if not cfg("kernel_services") or cfg("kernel_ext4"):
        raise SystemExit("needs kernel_services on and kernel_ext4 off; "
                         "see tools/test_kernel_ext4.py")


def shell_image(root: Path, script: str) -> Ext4Image:
    """Open a disposable rootfs with a shell script in place of console login."""
    # Run after Flight Director is up. Leave the real getty binary alone.
    config = Path("etc/flight/core/getty.yaml")
    service = replace_flight_field(config.read_text(), "executable", "/sbin/getty", "/bin/sh")
    service = replace_flight_field(service, "args", "/dev/console", json.dumps([script]))
    # The replacement shell doesn't implement getty's StageZero handshake.
    service = replace_flight_field(service, "notify", "true", "false")
    subprocess.run(["cp", "-c", "bazel-bin/rootfs.img", root], check=True)
    root.chmod(0o600)
    fs = Ext4Image.open(str(root))
    # The rootfs genrule flattens the source tree under /etc/flight.
    install_path(fs, f"etc/flight/{config.name}", service.encode())
    return fs


def prepare(root: Path) -> None:
    fs = shell_image(root, "/exec-test.sh")
    install_path(fs, "etc/profile-adastra", b"1\n")
    # A non-loadable trailer selects the >1 MiB streamed exec path without
    # enlarging the demo shipped in the kernel or the real root filesystem.
    demo = Path("bazel-bin/user/aarch64/zygote_demo").read_bytes()
    install_path(fs, "streamed-zygote", demo + bytes(1 << 20), 0o755)
    install_path(fs, "exec-test.sh", b"""\
exec >/dev/console 2>&1
/streamed-zygote || exit 1
export DAVEOS_EXEC_PROFILE=1
export DAVEOS_EXEC_PAGING=1
/bin/flight status || exit 1
/bin/flight status || exit 1
export DAVEOS_EXEC_PAGING=0
/bin/flight status || exit 1
echo EXEC-TEST-PASS
""", 0o755)
    fs.finish(str(root))


def boot(root: Path, dtb: Path, cache_mb: int, stop: bytes = b"EXEC-TEST-PASS",
         *, also_wait_for: bytes = b"", extra_after: bytes = b"", extra_seconds: float = 0,
         extra_bootargs: str = "", extra_qemu_args: tuple[str, ...] = (),
         smmu_stage: Optional[int] = 2, ram_mb: int = 4096,
         netdev: str = "user,id=net0,restrict=on",
         on_marker: Optional[tuple[bytes, Callable[[], None]]] = None,
         on_markers: tuple[tuple[bytes, Callable[[], None]], ...] = ()) -> str:
    # Recent virt boards force nested support even with a stage=1 global.
    # The 9.0 compatibility board permits a real stage-1-only negative test.
    safety = runpy.run_path("daveos_config.bzl")["cfg"]("kernel_safety")
    machine = ("virt-9.0" if smmu_stage == 1 else "virt") + ",gic-version=3"
    platform = ["-cpu", "host", "-accel", "hvf"]
    if safety:
        machine += ",virtualization=on"
        platform = ["-cpu", "cortex-a72", "-accel", "tcg", "-device", "sbsa-gwdt"]
    smmu_args = []
    if smmu_stage is not None:
        machine += ",iommu=smmuv3"
        smmu_args = ["-global", f"arm-smmuv3.stage={smmu_stage}"]
        extra_bootargs += " daveos.iommu=smmuv3"
    subprocess.run([
        "python3", "tools/mkbootargs_dtb.py", "-o", dtb, "--rng-seed-from-host",
        "--ram-mb", str(ram_mb), "daveos.mode=shell daveos.ncpu=2 daveos.gic=v3 "
        f"daveos.ext4_cache_mb={cache_mb} {extra_bootargs}".strip(),
    ], check=True)
    cmd = [
        "qemu-system-aarch64", "-M", machine, *smmu_args, *platform,
        "-smp", "2", "-m", str(ram_mb), "-display", "none",
        "-serial", "none", "-monitor", "none", "-chardev", "stdio,id=cons,signal=off",
        "-device", "virtio-serial-device", "-device", "virtconsole,chardev=cons",
        "-global", "virtio-mmio.force-legacy=false",
        "-drive", f"if=none,file={root},format=raw,id=hd0",
        "-device", "virtio-blk-device,drive=hd0",
        "-netdev", netdev, "-device", "virtio-net-device,netdev=net0",
        *extra_qemu_args,
        "-device", f"loader,file={dtb},addr=0x4c000000,force-raw=on",
        "-kernel", "bazel-bin/kernel.elf",
    ]
    log = bytearray()
    callbacks = list(on_markers)
    # Keep the 10 s kernel deadline. Under TCG, paging in AdAstra and
    # starting Flight's graph is a separate, slow userspace step.
    waiting_for_init = safety and bool(extra_after)
    if on_marker:
        callbacks.insert(0, on_marker)
    with subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT) as proc:
        deadline = time.monotonic() + 10
        try:
            while time.monotonic() < deadline:
                remaining = max(0, deadline - time.monotonic())
                if not select.select([proc.stdout], [], [], remaining)[0]:
                    break
                data = os.read(proc.stdout.fileno(), 8192)
                if not data:
                    break
                log.extend(data)
                if (stop in log and also_wait_for in log) or b"halting" in log:
                    break
                while callbacks and callbacks[0][0] in log:
                    _, callback = callbacks.pop(0)
                    callback()
                if waiting_for_init and b"init: exec /bin/adastra" in log:
                    deadline += 30
                    waiting_for_init = False
                # Extend only once, and only after the guest has booted and
                # announced the long-running userspace step.
                if extra_after and extra_after in log:
                    deadline += extra_seconds
                    extra_after = b""
        finally:
            proc.kill()
    return log.decode(errors="replace")


def check_startup(cache_mb: int) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        prepare(root)
        # Only the kernel ext4 cache implements daveos.ext4_cache_mb and
        # reports per-fill hits and misses. Other boot() callers use ext4d.
        log = boot(root, Path(tmp) / "bootargs.dtb", cache_mb,
                   extra_bootargs="daveos.ext4d_root=0")
    print(log)
    if f"rootfs: ext4 cache={cache_mb * 256} " not in log:
        raise SystemExit("unexpected ext4 cache size")
    if "EXEC-TEST-PASS" not in log or "init: adastra ready" not in log:
        raise SystemExit("AdAstra or flight status failed")
    if re.search(r"SIG(ILL|SEGV)|ld-daveos:|kernel sync exception", log):
        raise SystemExit("exception during startup")
    if "zygote parent ok" not in log:
        raise SystemExit("streamed executable lookup after fork failed")
    timing = re.search(r"init: adastra us to_entry=(\d+) entry_to_ready=(\d+)", log)
    total = re.search(r"init: adastra us total=(\d+)", log)
    if not timing or not total or sum(map(int, timing.groups())) != int(total[1]):
        raise SystemExit("missing or inconsistent AdAstra startup measurements")
    if "adastra ld: reloc fills=" not in log and "adastra ld: prefault fills=" not in log:
        raise SystemExit("missing AdAstra page-in profile")
    phases = ("main", "flags", "construct",
              "stagezero", "capcom", "flight_bind", "load_graphs", "check_loops",
              "flight_start", "capcom_connect", "ready")
    if not all(f"adastra: us phase={phase} " in log for phase in phases):
        raise SystemExit("missing AdAstra readiness phase marks")
    touch = re.search(r"adastra: touchmap_hex=([0-9a-f]+)", log)
    summary = re.search(
        r"adastra: touchmap start=\d+ end=\d+ npages=\d+ set=(\d+) bytes=(\d+)",
        log,
    )
    if touch and summary:
        raw = bytes.fromhex(touch.group(1))
        set_pages = int(summary.group(1))
        out = Path(__file__).resolve().parents[1] / "etc" / "adastra.touchmap"
        # Keep a useful map: ignore empty/tiny dumps and don't shrink a good one.
        if set_pages >= 1000 and (not out.exists() or len(out.read_bytes()) < 32 or
                                  out.read_bytes() != raw):
            prev = out.read_bytes() if out.exists() else b""
            prev_set = 0
            if len(prev) >= 40:
                import struct
                nbytes = struct.unpack_from("<Q", prev, 24)[0]
                prev_set = sum(bin(b).count("1") for b in prev[32:32 + nbytes])
            if set_pages + 100 >= prev_set:
                out.write_bytes(raw)
                print(f"wrote {out} ({len(raw)} bytes, set={set_pages})")
    elif "adastra: touchmap " not in log:
        raise SystemExit("missing AdAstra touchmap dump")
    loads = re.findall(r"exec: flight .*?bytes=(\d+) deferred=(\d+)", log)
    if len(loads) != 3 or any(int(d) == 0 for _, d in loads[:2]) or int(loads[2][1]):
        raise SystemExit("did not exercise paged and eager exec")
    if any(int(b) >= 1 << 20 for b, _ in loads[:2]) or int(loads[2][0]) <= 1 << 20:
        raise SystemExit("expected only headers and data before paged startup")
    phases = re.findall(
        r"^ld: (reloc|ctors) fills=(\d+) bytes=(\d+).*? hits=(\d+) misses=(\d+)", log, re.M
    )
    if [p[0] for p in phases] != ["reloc", "ctors"] * 2:
        raise SystemExit("expected text fill counters for paged startup only")
    for phase, fills, size, hits, misses in phases:
        if not 0 < int(fills) * 4096 <= int(size) <= int(fills) * 65536:
            raise SystemExit(f"invalid text fill counters for {phase}")
        if (int(hits) + int(misses)) * 4096 != int(size):
            raise SystemExit(f"incorrect ext4 data block accounting for {phase}")
    cold = sum(int(p[4]) for p in phases[:2])
    warm = sum(int(p[4]) for p in phases[2:])
    print(f"{cache_mb} MiB: first={cold} repeat={warm} executable block misses")
    if cold == 0 or (cache_mb == 64 and warm >= cold // 10):
        raise SystemExit("expected cold reads and a mostly cached repeat launch")
    if re.findall(r"ld: us .*?linear_probes=(\d+)", log) != ["0"] * 4:
        raise SystemExit("expected four GNU hash loads without linear scans")


if __name__ == "__main__":
    for size_mb in (16, 64):
        check_startup(size_mb)
