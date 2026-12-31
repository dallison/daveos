"""Exercise netd UDP, ARP and ping or, without kernel_services, kernel loopback.

Run python3 tools/test_udp_service.py from the repo root after building
//:kernel, //:rootfs_img and //user/services:udp_test.
"""

from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import re
import runpy
import socket
import tempfile
import threading

from mkext4 import install_path
from test_exec_startup import boot, shell_image
from test_services import NET_SERVICES

SCRIPT = b"""\
exec >/dev/console 2>&1
exec /bin/bash /udp-service.sh
"""

BEGIN = b"""\
set -e
trap 'echo UDP-TEST-FAIL line $LINENO; echo UDP-TEST-END' ERR
if pidof netd; then false; fi
"""

SERVICE = b"""\
/sbin/drvd netnic /sbin/virtionetd &
nic=$!
/sbin/drvd net /sbin/netd &
net=$!
/udp_test loopback
for i in {1..100}; do
  if test -r /sys/class/net/virtio-net0/address; then break; fi
  sleep 0.02
done
test -r /sys/class/net/virtio-net0/address
pidof virtionetd
pidof netd
echo 'UDP-TEST: starting DHCP'
/sbin/dhcp virtio-net0
# Resolve SLIRP's IPv6 router before and after losing all neighbor state.
/sbin/ifconfig virtio-net0 fec0::15 prefix 64 gateway fec0::2
/bin/ping fec0::2 1
port=%d
/udp_test wire "$port"
/udp_test stale $(pidof netd)
/udp_test recover "$port"
/bin/ping fec0::2 1
# Recovery includes a 2 s unanswered lookup, well past the 50 ms
# accounting interval for both direct NIC and loopback traffic.
for dev in virtio-net0 lo; do
  seen=0
  while read -r counter value; do
    case "$counter" in
      rx_packets|tx_packets|rx_bytes|tx_bytes)
        test "$value" -gt 0
        seen=$((seen + 1))
        ;;
    esac
  done < "/sys/class/net/$dev/stats"
  test "$seen" -eq 4
done
kill -TERM $net
wait $net
/udp_test unavailable
/sbin/drvd net /sbin/netd &
net=$!
/udp_test loopback
kill -TERM $net
wait $net
kill -TERM $nic
wait $nic
"""

END = b"""\
echo UDP-TEST-PASS
echo UDP-TEST-END
"""


def prepare(root: Path, body: bytes, extra_tests: tuple[str, ...] = ()) -> None:
    image = shell_image(root, "/udp-start.sh")
    try:
        # Own both driver bindings and port 68; prevent Flight's fallback
        # network setup and servers from racing DHCP or netd restarts.
        for name in ("net_services", "virtio_net", "network", "sshd", "telnetd", "ftpd"):
            config = NET_SERVICES.replace(b"net_services", name.encode())
            install_path(image, f"etc/flight/{name}.pb.txt", config)
        for name in ("udp_test", *extra_tests):
            test = (Path("bazel-bin/user/services") / name).read_bytes()
            install_path(image, name, test, 0o755)
        install_path(image, "udp-start.sh", SCRIPT, 0o755)
        install_path(image, "udp-service.sh", BEGIN + body + END, 0o755)
        image.finish(str(root))
    finally:
        image.close()


def host_peer(peer: socket.socket, stopped: threading.Event) -> None:
    # Shift the pattern by one after the crash: neither a duplicate request
    # nor a delayed response from the first generation can pass for recovery.
    pattern = bytes((i + (i >> 8)) & 255 for i in range(4100))
    peer.settimeout(0.1)
    for offset, phase in enumerate(("before restart", "after restart")):
        while not stopped.is_set():
            try:
                data, addr = peer.recvfrom(65535)
            except socket.timeout:
                continue
            if data != pattern[offset:offset + 4099]:
                raise ValueError(f"corrupt UDP request {phase} ({len(data)} bytes)")
            peer.sendto(data[1:1028], addr)
            break
        else:
            raise RuntimeError(f"missing guest UDP request {phase}")


def run() -> None:
    cfg = runpy.run_path("daveos_config.bzl")["cfg"]
    if not cfg("kernel_udp") or not cfg("kernel_ipv6"):
        raise SystemExit("UDP test needs kernel_udp and kernel_ipv6 enabled")
    services = cfg("kernel_services")
    if services and not cfg("kernel_packet"):
        raise SystemExit("UDP service test needs kernel_packet for ARP capture")
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        dtb = Path(tmp) / "bootargs.dtb"
        if not services:
            prepare(root, b"/udp_test loopback\n")
            log = boot(root, dtb, 64, stop=b"UDP-TEST-END")
            print(log)
        else:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer, \
                    ThreadPoolExecutor(max_workers=1) as pool:
                peer.bind(("127.0.0.1", 0))
                prepare(root, SERVICE % peer.getsockname()[1])
                stopped = threading.Event()
                reply = pool.submit(host_peer, peer, stopped)
                try:
                    # SLIRP restrict=on blocks 10.0.2.2 -> host loopback.
                    # Keep the 10 s boot limit. After boot allow two 3 s
                    # DHCP retries and the deliberate 2 s neighbor timeout.
                    log = boot(root, dtb, 64, stop=b"UDP-TEST-END", netdev="user,id=net0",
                               extra_after=b"UDP-TEST: starting DHCP", extra_seconds=8)
                finally:
                    stopped.set()
                print(log)
                reply.result()
    if ("UDP-TEST-PASS" not in log
            or (services and ("virtio-net0: dhcp inet 10.0.2.15 " not in log
                              or log.count("ping fec0::2 ok") != 2))
            or re.search(r"UDP-TEST-FAIL|fault: pid|kernel sync exception", log)):
        raise SystemExit("UDP test failed")


if __name__ == "__main__":
    run()
