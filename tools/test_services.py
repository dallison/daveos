"""Test userspace driver services in disposable QEMU images.

Needs kernel_services, kernel_tcp and kernel_udp enabled in daveos_config.bzl:

  bazel build //:kernel //:rootfs_img //kernel/modules/gpio:gpio_ko \\
      //kernel/modules/i2c:i2c_ko //kernel/modules/spi:spi_ko \\
      //kernel/modules/svcbench:svcbench_ko //kernel/modules/virtio_net:virtio_net_ko \\
      //user/services:all

Run from the repository root with python3 tools/test_services.py. The same
device checks and benchmark run against gpio.ko and then against gpiod on each
transport. --bulk only measures read and write payloads.
"""

from pathlib import Path
import re
import sys
import tempfile

from mkext4 import install_path
from test_exec_startup import boot, shell_image

BINARIES = {
    "sbin/drvd": "user/services/drvd",
    "sbin/gpiod": "user/services/gpiod",
    "sbin/netd": "user/services/netd",
    "sbin/squashfsd": "user/services/squashfsd",
    "sbin/svcbenchd": "user/services/svcbenchd",
    "sbin/virtionetd": "user/services/virtionetd",
    "lib/modules/svcbench.ko": "kernel/modules/svcbench/svcbench.ko",
    "bin/demo/service_demo": "user/services/service_demo",
    "lib/modules/gpio.ko": "kernel/modules/gpio/gpio.ko",
    "lib/modules/i2c.ko": "kernel/modules/i2c/i2c.ko",
    "lib/modules/spi.ko": "kernel/modules/spi/spi.ko",
    "lib/modules/virtio_net.ko": "kernel/modules/virtio_net/virtio_net.ko",
}

# Empty Flight subsystem for tests that manage their own network drivers.
NET_SERVICES = b"""\
subsystem:
  - name: net_services
    dep: [syslogd]
interface: [net_services]
autostart: [net_services]
"""

COMPARE = b"""\
exec >/dev/console 2>&1
exec /bin/bash /services-compare.sh
"""

COMPARE_BASH = b"""\
set -e
trap 'echo SERVICES-TEST-FAIL line $LINENO' ERR
T=/bin/demo/service_demo
mem() { echo "mem $1: $(grep MemFree /proc/meminfo)"; }

# Let Flight finish starting, so that it does not disturb the benchmark.
sleep 1.5
mem idle
/sbin/insmod /lib/modules/gpio.ko
mem module
$T device
$T bench module
# The two backends exclude each other.
if /sbin/drvd gpio /sbin/gpiod; then false; fi
$T bench module
/sbin/rmmod gpio
if (exec 9<>/dev/gpiochip0) 2>/dev/null; then false; fi

/sbin/drvd gpio /sbin/gpiod &
drvd=$!
sleep 0.2
mem service
$T device
$T bench subspace
if /sbin/insmod /lib/modules/gpio.ko; then false; fi
$T bench subspace
# Bus modules claim their pins; the already-running gpiod must refuse them.
/sbin/insmod /lib/modules/i2c.ko
/sbin/insmod /lib/modules/spi.ko
$T pinmux claimed
$T pinmuxgpiod claimed
/sbin/rmmod spi
/sbin/rmmod i2c
$T pinmux clear
$T pinmuxgpiod clear
/bin/demo/gpio_demo
$T stale
kill -TERM $drvd
wait $drvd

/sbin/drvd --transport=pipe gpio /sbin/gpiod &
drvd=$!
sleep 0.2
$T device
$T bench pipe
$T bench pipe
$T stale
kill -TERM $drvd
wait $drvd
if (exec 9<>/dev/gpiochip0) 2>/dev/null; then false; fi

# A supervisor that dies without cleaning up takes the driver with it.
/sbin/drvd gpio /sbin/gpiod &
drvd=$!
sleep 0.2
$T device
kill -KILL $drvd
wait $drvd || test $? = 137
sleep 0.2
if (exec 9<>/dev/gpiochip0) 2>/dev/null; then false; fi
if ps | grep -q '[g]piod'; then false; fi

for args in "subspace 1" "subspace 16" "pipe 1"; do
  set -- $args
  /sbin/drvd --transport=$1 bench /sbin/svcbenchd echo $2 &
  drvd=$!
  sleep 0.2
  $T payload
  kill -TERM $drvd
  wait $drvd
done

# netd exclusively owns both transports. Keep it up through DHCP below.
$T net stopped
/sbin/drvd net /sbin/netd &
drvd=$!
$T net netd
old=$(pidof netd)
kill -9 "$old"
for i in {1..100}; do
  if pidof -q -o "$old" netd; then break; fi
  sleep 0.02
done
pidof -q -o "$old" netd
$T net netd
net_supervisor=$drvd

# virtionetd and netd share Ethernet frames over a private Subspace pair.
/sbin/rmmod virtio_net 2>/dev/null || true
/sbin/drvd netnic /sbin/virtionetd &
drvd=$!
sleep 0.3
/sbin/dhcp --slirp-fallback virtio-net0
# A competing module must fail without resetting the live driver's queues.
if /sbin/insmod /lib/modules/virtio_net.ko; then false; fi
/bin/ping 10.0.2.2 2
kill -9 $(pidof virtionetd)
sleep 0.4
/sbin/dhcp --slirp-fallback virtio-net0
/bin/ping 10.0.2.2 2
kill -TERM $drvd
wait $drvd
# Fallback to kernel virtio_net.ko after virtionetd stops.
/sbin/insmod /lib/modules/virtio_net.ko
/sbin/dhcp --slirp-fallback virtio-net0
/bin/ping 10.0.2.2 2
kill -TERM $net_supervisor
wait $net_supervisor
$T net stopped

# Phase E1+E2: userspace SquashFS filesystem service (squashfsd).
# A mount must cover a directory on a filesystem, not a tmpfs vnode.
mkdir -p /mnt /tmp/sqsrc/sub
echo "hello svcfs" > /tmp/sqsrc/hello.txt
echo "nested file" > /tmp/sqsrc/sub/nested.txt
ln -s hello.txt /tmp/sqsrc/link
long_target=$(printf './%.0s' {1..150})hello.txt
ln -s "$long_target" /tmp/sqsrc/long-link
long_name=$(printf 'n%.0s' {1..255})
echo "long name" > "/tmp/sqsrc/$long_name"
cp /services-big.bin /tmp/sqsrc/big.bin
cp /bin/cat /tmp/sqsrc/sub/cat
/bin/mksquashfs /tmp/sqsrc /tmp/test.sqfs
chmod 600 /tmp/test.sqfs
/sbin/drvd fs /sbin/squashfsd &
drvd=$!
sleep 0.2
# Failed mounts must release their source descriptors.
driver=$(pidof squashfsd)
before=$(ls /proc/$driver/fd | wc -l)
for i in 1 2 3 4 5; do
  if /sbin/mount -t svcfs /services-big.bin /mnt 2>/dev/null; then false; fi
done
test "$(ls /proc/$driver/fd | wc -l)" -eq "$before"
# A relative path belongs to the mounting process, not the driver.
(cd /tmp && /sbin/mount -t svcfs test.sqfs /mnt)
test -z "$(/sbin/losetup -a)"
test "$(cat /mnt/hello.txt)" = "hello svcfs"
test "$(cat /mnt/sub/nested.txt)" = "nested file"
test "$(/bin/demo/service_demo execat /mnt/sub/cat < /mnt/hello.txt)" = "hello svcfs"
test "$(/bin/demo/service_demo execat /mnt/sub cat < /mnt/hello.txt)" = "hello svcfs"
test "$(cat /mnt/sub/../hello.txt)" = "hello svcfs"
test "$(cat /mnt/link)" = "hello svcfs"
test "$(readlink /mnt/long-link)" = "$long_target"
test "$(cat "/mnt/$long_name")" = "long name"
test "$(wc -c < /mnt/big.bin)" -eq 196864
test "$(md5sum < /mnt/big.bin)" = "$(md5sum < /services-big.bin)"
if (echo change > /mnt/hello.txt) 2>/dev/null; then false; fi
if (: > /mnt/hello.txt) 2>/dev/null; then false; fi
if /sbin/mount -t tmpfs none /mnt/sub 2>/dev/null; then false; fi
ls /mnt | grep -q hello.txt
df /mnt
# Both bind mounts and detached vnodes must keep the source alive.
mkdir -p /mnt-bind
exec 8</mnt/sub/nested.txt
/sbin/mount --bind /mnt/sub /mnt-bind
/sbin/umount /mnt
test "$(cat /mnt-bind/nested.txt)" = "nested file"
/sbin/umount /mnt-bind
/sbin/mount -t svcfs /tmp/test.sqfs /mnt
test "$(cat <&8)" = "nested file"
exec 8<&-
# Crash squashfsd while mounted: reads fail, umount succeeds, restart works.
kill -9 $(pidof squashfsd)
sleep 0.3
if cat /mnt/hello.txt 2>/dev/null; then false; fi
/sbin/umount /mnt
/sbin/mount -t svcfs /tmp/test.sqfs /mnt
test "$(cat /mnt/hello.txt)" = "hello svcfs"
/sbin/umount /mnt
kill -TERM $drvd
wait $drvd
/bin/mksquashfs --uncompressed /tmp/sqsrc /tmp/plain.sqfs
/sbin/drvd --transport=pipe fs /sbin/squashfsd &
drvd=$!
sleep 0.2
/sbin/losetup /dev/loop0 /tmp/plain.sqfs
/sbin/mount -t svcfs /dev/loop0 /mnt
if /sbin/losetup -d /dev/loop0 2>/dev/null; then false; fi
test "$(md5sum < /mnt/big.bin)" = "$(md5sum < /services-big.bin)"
test "$(readlink /mnt/long-link)" = "$long_target"
exec 8</mnt/hello.txt
/sbin/umount /mnt
if /sbin/losetup -d /dev/loop0 2>/dev/null; then false; fi
test "$(cat <&8)" = "hello svcfs"
exec 8<&-
# Release is asynchronous; a subsequent request waits behind it.
/sbin/mount -t svcfs /tmp/test.sqfs /mnt
/sbin/losetup -d /dev/loop0
/sbin/umount /mnt
kill -TERM $drvd
wait $drvd
rm /tmp/plain.sqfs /tmp/test.sqfs
echo "svcfs: compressed and uncompressed mounts PASS"

# A driver that never starts is not restarted forever.
if /sbin/drvd gpio /nonexistent; then false; fi

/sbin/insmod /lib/modules/gpio.ko
$T device
/sbin/rmmod gpio
echo SERVICES-TEST-PASS
"""

BULK = b"""\
exec >/dev/console 2>&1
exec /bin/bash /services-bulk.sh
"""

BULK_BASH = b"""\
set -e
trap 'echo SERVICES-TEST-FAIL line $LINENO' ERR
T=/bin/demo/service_demo
sleep 1.5
echo measuring payloads
/sbin/insmod /lib/modules/svcbench.ko
$T bulk module
/sbin/rmmod svcbench
for args in "subspace 1" "subspace 16" "pipe 1"; do
  set -- $args
  /sbin/drvd --transport=$1 bench /sbin/svcbenchd null $2 &
  drvd=$!
  sleep 0.2
  $T bulk $1-$2
  kill -TERM $drvd
  wait $drvd
done
echo SERVICES-TEST-PASS
"""

FAULTS = b"""\
exec >/dev/console 2>&1
# The leak check reads MemFree, which Flight is still using up at first.
sleep 2
/bin/demo/service_demo faults && echo SERVICES-TEST-PASS || echo SERVICES-TEST-FAIL
"""


def run(script: bytes, extra: dict[str, bytes], **kwargs) -> str:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        image = shell_image(root, "/services-test.sh")
        try:
            # Keep Flight's drivers, DHCP client and TCP servers from racing
            # the guest's manual starts, restarts and NIC module handoff.
            for name in ("net_services", "virtio_net", "network", "sshd", "telnetd", "ftpd"):
                config = NET_SERVICES.replace(b"net_services", name.encode())
                install_path(image, f"etc/flight/{name}.yaml", config)
            for dest, src in BINARIES.items():
                install_path(image, dest, (Path("bazel-bin") / src).read_bytes(), 0o755)
            for dest, data in extra.items():
                install_path(image, dest, data, 0o755)
            install_path(image, "services-test.sh", script, 0o755)
            image.finish(str(root))
        finally:
            image.close()
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"SERVICES-TEST-", **kwargs)
    print(log)
    if "SERVICES-TEST-PASS" not in log or re.search(r"fault: pid|kernel sync exception", log):
        raise SystemExit("userspace service test failed")
    return log


if __name__ == "__main__":
    if "--bulk" in sys.argv[1:]:
        # 80 measurements of 0.3 s each.
        run(BULK, {"services-bulk.sh": BULK_BASH}, extra_after=b"measuring payloads",
            extra_seconds=40)
        sys.exit()
    # Several backends, each with restarts and benchmarks, after the boot.
    run(COMPARE, {"services-compare.sh": COMPARE_BASH,
                  "services-big.bin": bytes(range(256)) * 769}, extra_after=b"mem idle",
        extra_seconds=30)
    # The request timeout is 5 seconds, tested on both transports.
    run(FAULTS, {}, extra_after=b"waiting for the 5 s request timeout", extra_seconds=18)
