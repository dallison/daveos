"""Compare staged and split TX over private NIC channels. Build as for test_multi_nic."""

from pathlib import Path
import re
import tempfile

from test_exec_startup import boot
from test_multi_nic import SECOND_NIC
from test_udp_service import prepare


def run() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        prepare(root, b"/wifi_rx_test --bench\n", ("wifi_rx_test",))
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"UDP-TEST-END",
                   extra_qemu_args=SECOND_NIC)
    rows = re.findall(r"PEER-TX (\w+) frames=(\d+) copied=(\d+) cpu_ns=(\d+) wall_ns=(\d+)", log)
    if ([r[0] for r in rows] != ["staged", "split"] * 2
            or any(int(row[1]) != 32768 for row in rows)
            or "WIFI-RX-PASS" not in log or "UDP-TEST-PASS" not in log
            or re.search(r"UDP-TEST-FAIL|fault: pid|kernel sync exception", log)):
        raise SystemExit(log)
    for mode in ("staged", "split"):
        runs = [tuple(map(int, row[1:])) for row in rows if row[0] == mode]
        frames, copied, cpu, wall = map(sum, zip(*runs))
        # A full frame is copied into and out of Subspace. Only the staged
        # path also appends the segment to the IP header in private memory.
        expected = 2 * 1514 * frames
        if mode == "staged":
            expected += sum(1514 - (34, 54, 62)[i % 3] for run in runs for i in range(run[0]))
        if not frames or copied != expected or not cpu or not wall:
            raise SystemExit(log)
        print(f"{mode}: {frames} frames, {copied} bytes copied, "
              f"{cpu / frames:.0f} CPU ns/frame, {frames * 1e9 / wall:.0f} frames/s")


if __name__ == "__main__":
    run()
