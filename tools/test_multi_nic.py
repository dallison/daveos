"""Two virtio NICs and synthetic Wi-Fi RX. Build as for test_udp_service
plus //user/services:wifi_rx_test.
"""

from pathlib import Path
import re
import tempfile

from test_exec_startup import boot
from test_udp_service import prepare


CHECK = b"""\
/wifi_rx_test
ready() {
  for i in {1..100}; do
    if test -r "/sys/class/net/$1/address"; then return 0; fi
    sleep 0.02
  done
  return 1
}
both() {
  /bin/ping 10.0.2.2 1
  /bin/ping 10.0.3.2 1
}
identities() {
  test "$(pidof drvd:netd)" = "$stack"
  test "$(pidof drvd:virtionetd)" = "$first"
  test "$(pidof drvd:virtnetd:1)" = "$second"
  ps -e -o user,ppid,comm > /run/nic-owners
  grep -q "^drv-net  *$stack  *netd$" /run/nic-owners
  grep -q "^drv-nic0  *$first  *virtionetd$" /run/nic-owners
  grep -q "^drv-nic1  *$second  *virtionetd$" /run/nic-owners
}
# Start in reverse order. Ordinals must identify devices, not bind order.
/sbin/drvd netnic:1 /sbin/virtionetd &
second=$!
ready virtio-net1
/sbin/drvd net /sbin/netd &
stack=$!
/udp_test loopback
echo MULTI-NIC-DHCP
/sbin/dhcp virtio-net1
/sbin/drvd netnic /sbin/virtionetd &
first=$!
ready virtio-net0
identities
if /sbin/drvd netnic:0 /bin/true; then false; fi
if /sbin/drvd netnic:2 /bin/true; then false; fi
/sbin/dhcp virtio-net0
both

# Restart the stack without reconfiguring either device.
drivers=$(pidof virtionetd)
/udp_test stale $(pidof netd)
both
test "$drivers" = "$(pidof virtionetd)"

# Stop the second supervisor during an ARP lookup on the first.
current=$(pidof netd)
fds=$(ls /proc/$current/fd | wc -l)
/udp_test detach "$second"
wait "$second"
/bin/ping 10.0.2.2 1
first_driver=$(pidof virtionetd)
test "$(ls /proc/$current/fd | wc -l)" -lt "$fds"
/sbin/drvd netnic:1 /sbin/virtionetd &
second=$!
ready virtio-net1
/sbin/dhcp virtio-net1
both
test "$(ls /proc/$current/fd | wc -l)" -eq "$fds"

# Crash the default driver under its existing binding, with NIC 1 live.
kill -9 "$first_driver"
for i in {1..100}; do
  if test ! -r "/proc/$first_driver/comm"; then break; fi
  sleep 0.02
done
test ! -r "/proc/$first_driver/comm"
ready virtio-net0
/bin/ping 10.0.3.2 1
/sbin/dhcp virtio-net0
both
identities
test "$(ls /proc/$current/fd | wc -l)" -eq "$fds"

# Releasing the default binding must leave the other lease usable too.
kill -TERM "$first"
wait "$first"
test ! -r /sys/class/net/virtio-net0/address
/bin/ping 10.0.3.2 1
test "$current" = "$(pidof netd)"
kill -TERM "$second" "$stack"
wait "$second"
wait "$stack"
echo MULTI-NIC-PASS
"""


def run() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        prepare(root, CHECK, ("wifi_rx_test",))
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"UDP-TEST-END",
                   extra_qemu_args=(
                       "-netdev", "user,id=net1,net=10.0.3.0/24,restrict=on",
                       "-device", "virtio-net-device,netdev=net1,mac=52:54:00:12:34:57",
                   ),
                   # Four DHCP negotiations and a deliberate 2 s ARP timeout.
                   extra_after=b"MULTI-NIC-DHCP", extra_seconds=14)
    print(log)
    if ("WIFI-RX-PASS" not in log or "MULTI-NIC-PASS" not in log or "UDP-TEST-PASS" not in log
            or "drvd: bind netnic:0:" not in log or "drvd: bind netnic:2:" not in log
            or log.count("virtio-net0: dhcp inet 10.0.2.15 ") != 2
            or log.count("virtio-net1: dhcp inet 10.0.3.15 ") != 2
            or re.search(r"UDP-TEST-FAIL|fault: pid|kernel sync exception|DMA did not stop", log)):
        raise SystemExit("multi-NIC test failed")


if __name__ == "__main__":
    run()
