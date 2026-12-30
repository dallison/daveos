"""Exercise exclusive netd TCP with a disposable QEMU guest and local peers.

Run python3 tools/test_tcp_service.py from the repo root after building
//:kernel and //:rootfs_img. A non-service configuration checks kernel TCP.
"""

from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import re
import runpy
import socket
import tempfile
import threading
import time

from mkext4 import install_path
from test_exec_startup import boot, shell_image
from test_services import NET_SERVICES

LOCAL = "127.0.0.1"
WIRE_BYTES = 32768 + 37

SCRIPT = b"""\
exec >/dev/console 2>&1
exec /bin/bash /tcp-service.sh
"""

GUEST = b"""\
set -e
trap 'echo TCP-TEST-FAIL line $LINENO; echo TCP-TEST-END' ERR
T=/bin/demo/tcp_demo
/sbin/drvd netnic /sbin/virtionetd &
nic=$!
/sbin/drvd net /sbin/netd &
net=$!
$T loopback
for i in {1..100}; do
  if test -r /sys/class/net/virtio-net0/address; then break; fi
  sleep 0.02
done
test -r /sys/class/net/virtio-net0/address
pidof virtionetd
pidof netd
echo 'TCP-TEST: starting DHCP and TCP handshakes'
/sbin/dhcp virtio-net0
$T wire %d %d
/bin/tcptest 18084

$T stale $(pidof netd)
kill -TERM $net
wait $net
$T unavailable
/sbin/drvd net /sbin/netd &
net=$!
$T loopback
kill -TERM $net
wait $net
kill -TERM $nic
wait $nic
echo TCP-TEST-PASS
echo TCP-TEST-END
"""


def prepare(root: Path, port: int, refused: int) -> None:
    image = shell_image(root, "/tcp-start.sh")
    try:
        # Own both bindings. Also suppress Flight's DHCP fallback, NTP and
        # servers, which would compete for port 68 or race the netd restarts.
        for name in ("net_services", "virtio_net", "network", "sshd", "telnetd", "ftpd"):
            config = NET_SERVICES.replace(b"net_services", name.encode())
            install_path(image, f"etc/flight/{name}.pb.txt", config)
        install_path(image, "tcp-start.sh", SCRIPT, 0o755)
        install_path(image, "tcp-service.sh", GUEST % (port, refused), 0o755)
        image.finish(str(root))
    finally:
        image.close()


def pattern(seed: int) -> bytes:
    return bytes((seed + i + (i >> 8)) & 255 for i in range(WIRE_BYTES))


def receive(conn: socket.socket, seed: int) -> None:
    data = bytearray()
    deadline = time.monotonic() + 3
    while len(data) < WIRE_BYTES:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError(f"TCP payload {seed}: only {len(data)} bytes")
        conn.settimeout(remaining)
        chunk = conn.recv(WIRE_BYTES - len(data))
        if not chunk:
            raise EOFError(f"TCP payload {seed}: EOF at {len(data)} bytes")
        data.extend(chunk)
    if data != pattern(seed):
        raise ValueError(f"TCP payload {seed} corrupted")
    conn.settimeout(3)


def host_peers(listener: socket.socket, forwarded: int, stopped: threading.Event) -> None:
    # The guest opens a blocking and then a nonblocking connection. Only
    # initiate hostfwd after the guest has proved its listener is ready.
    listener.settimeout(0.1)
    for i in range(2):
        while not stopped.is_set():
            try:
                conn, _ = listener.accept()
                break
            except socket.timeout:
                continue
        else:
            raise RuntimeError(f"missing guest TCP connection {i + 1}")
        with conn:
            receive(conn, 10 + i)
            conn.sendall(pattern(20 + i))
    with socket.create_connection((LOCAL, forwarded), timeout=3) as conn:
        conn.sendall(pattern(30))
        receive(conn, 40)
        conn.sendall(bytes([50]))


def kernel_loopback() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        image = shell_image(root, "/tcp-start.sh")
        try:
            install_path(image, "tcp-start.sh", SCRIPT, 0o755)
            install_path(image, "tcp-service.sh", b"""\
if ! pidof netd && /bin/tcptest 18084; then echo KERNEL-TCP-PASS; fi
echo TCP-TEST-END
""", 0o755)
            image.finish(str(root))
        finally:
            image.close()
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"TCP-TEST-END")
    print(log)
    if "KERNEL-TCP-PASS" not in log:
        raise SystemExit("kernel TCP loopback failed")


def run() -> None:
    cfg = runpy.run_path("daveos_config.bzl")["cfg"]
    if not cfg("kernel_tcp"):
        raise SystemExit("TCP test needs kernel_tcp enabled")
    if not cfg("kernel_services"):
        return kernel_loopback()
    with tempfile.TemporaryDirectory() as tmp, socket.socket() as listener, \
            socket.socket() as refused:
        listener.bind((LOCAL, 0))
        listener.listen()
        # Reserve a distinct port until the forwarding port is chosen. Darwin
        # can silently drop SYNs to a bound, non-listening socket; release it
        # before connecting so the host actually sends a reset.
        refused.bind((LOCAL, 0))
        root = Path(tmp) / "root.img"
        prepare(root, listener.getsockname()[1], refused.getsockname()[1])
        with socket.socket() as reservation:
            reservation.bind((LOCAL, 0))
            forwarded = reservation.getsockname()[1]
        refused.close()

        # SLIRP restrict=on blocks the guest's 10.0.2.2 -> host loopback
        # connections. All host listeners here bind only to 127.0.0.1.
        netdev = f"user,id=net0,hostfwd=tcp:{LOCAL}:{forwarded}-:18080"
        stopped = threading.Event()
        with ThreadPoolExecutor(max_workers=1) as pool:
            peers = pool.submit(host_peers, listener, forwarded, stopped)
            try:
                # boot() retains its 10 s deadline until the booted guest
                # explicitly starts DHCP (3 s retries) and wire handshakes.
                log = boot(root, Path(tmp) / "bootargs.dtb", 64, netdev=netdev,
                           stop=b"TCP-TEST-END", extra_seconds=8,
                           extra_after=b"TCP-TEST: starting DHCP and TCP handshakes")
            finally:
                stopped.set()
            print(log)
            peers.result()
    if ("TCP-TEST-PASS" not in log or "virtio-net0: dhcp inet 10.0.2.15 " not in log
            or re.search(r"TCP-TEST-FAIL|fault: pid|kernel sync exception", log)):
        raise SystemExit("exclusive netd TCP test failed")


if __name__ == "__main__":
    run()
