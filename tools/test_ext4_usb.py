"""Exercise ext4d -> usbstoraged on disposable QEMU disks, never host devices."""

from pathlib import Path
import re
import struct
import tempfile

from mkext4 import BLOCK_SIZE, Ext4Image, JOURNAL_INO, ROOT_INO, SECTOR, install_path
from test_exec_startup import boot, require_ext4d, shell_image
from test_ext4_recovery import recovery_image


GUEST = b"""\
set -e
trap 'echo "line $LINENO FAIL-USB-EXT4"' ERR
echo 'USB test login: '
mkdir -p /mnt /mnt2
until /bin/flight status | grep -q '^usb .*online .*online'; do sleep 0.05; done
/sbin/drvd --transport="$transport" ext4 /sbin/ext4d &
filesystem=$!
wait_disk() {
    for i in {1..150}; do
        if (exec 9<"$volume") 2>/dev/null; then return 0; fi
        sleep 0.02
    done
    return 1
}
sleep 0.2
wait_disk
driver=$(pidof ext4d)
if test "$volume" = /dev/sda1; then
    # No filesystem on the enclosing disk: a failed mount must drop its grant.
    if /sbin/mount -t svcext4 /dev/sda /mnt 2>/dev/null; then false; fi
fi
exec 7<>/dev/sda
if /sbin/mount -t svcext4 "$volume" /mnt 2>/dev/null; then false; fi
exec 7>&-
/sbin/mount -t svcext4 "$volume" /mnt
test "$(cat /mnt/marker)" = new
if (exec 7<>/dev/sda) 2>/dev/null; then false; fi
if (exec 7<"$volume") 2>/dev/null; then false; fi
if /sbin/mount -t svcext4 "$volume" /mnt2 2>/dev/null; then false; fi
# Only the client moves. Count the actual journal and home writes, not
# just the 196864 bytes in the first write syscall.
cg=/sys/fs/cgroup
echo +io > "$cg/cgroup.subtree_control"
mkdir "$cg/ext4-client"
echo $$ > "$cg/ext4-client/cgroup.procs"
/bin/demo/service_demo ext4 /mnt/data
echo $$ > "$cg/cgroup.procs"
cat "$cg/ext4-client/io.stat"
rmdir "$cg/ext4-client"
echo acknowledged > /mnt/tmp
mv /mnt/tmp /mnt/last
exec 8</mnt/last
/sbin/umount /mnt
if (exec 7<>/dev/sda) 2>/dev/null; then false; fi
test "$(cat <&8)" = acknowledged
exec 8<&-
wait_disk
/sbin/mount -t svcext4 "$volume" /mnt
test "$(cat /mnt/last)" = acknowledged
kill -9 "$driver"
sleep 0.3
test "$(pidof ext4d)" != "$driver"
if cat /mnt/last 2>/dev/null; then false; fi
/sbin/umount /mnt
wait_disk
echo USB-EXT4-RESTARTS
for d in usbstoraged usbd xhcid; do
    /sbin/mount -t svcext4 "$volume" /mnt
    exec 8<>/mnt/last
    test "$(cat /mnt/last)" = acknowledged
    old=$(pidof "$d")
    kill -9 "$old"
    # The exclusive mount prevents a raw open until a fresh disk appears.
    wait_disk
    pidof -q -o "$old" "$d"
    # A new generation must not revive the old mount, even on cache hits.
    if cat /mnt/last 2>/dev/null; then false; fi
    /bin/demo/service_demo ext4-stale 8
    /sbin/mount -t svcext4 "$volume" /mnt2
    /sbin/umount /mnt
    exec 8>&-
    test "$(cat /mnt2/last)" = acknowledged
    test "$(wc -c < /mnt2/data)" -eq 65539
    /sbin/umount /mnt2
    wait_disk
done
kill -TERM "$filesystem"
wait "$filesystem"
/bin/flight stop usb
echo PASS-USB-EXT4
"""


def check_flushes(trace: Path, fs: Ext4Image, start: int) -> None:
    """Group WRITE(10) LBAs by SYNCHRONIZE CACHE(10) at the USB device."""
    stages = []
    pending = []
    for command, lba in re.findall(r"command (\d+) lba (\d+)", trace.read_text()):
        if int(command) == 0x2A:
            pos = int(lba) * SECTOR - start
            assert 0 <= pos < fs.nblocks * BLOCK_SIZE and pos % BLOCK_SIZE == 0
            pending.append(pos // BLOCK_SIZE)
        elif int(command) == 0x35 and pending:
            stages.append(pending)
            pending = []
    assert not pending, "unflushed USB writes"
    inode = fs._read_inode(JOURNAL_INO)
    journal = [fs._phys_of_logical(inode, i)
               for i in range(struct.unpack_from("<I", inode, 4)[0] // BLOCK_SIZE)]
    marker = fs._read_inode(fs._dir_lookup(ROOT_INO, "marker"))
    assert stages[:2] == [[fs._phys_of_logical(marker, 0)], [journal[0]]], stages[:2]
    transactions = stages[2:]
    assert transactions and len(transactions) % 6 == 0, transactions
    for i in range(0, len(transactions), 6):
        invalidate, body, dirty, commit, home, clean = transactions[i:i + 6]
        n = len(home)
        assert invalidate == [journal[1], journal[2 + n]]
        assert body == journal[2:2 + n] + [journal[1]]
        assert dirty == clean == [journal[0]]
        assert commit == [journal[2 + n]]
        assert not set(home).intersection(journal)
    print(f"USB flush order verified: replay and {len(transactions) // 6} transactions")


def check(partition: bool) -> None:
    volume = "/dev/sda1" if partition else "/dev/sda"
    transport = "pipe" if partition else "subspace"
    print(f"ext4 USB: {volume} via {transport}")
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "root.img"
        usb = Path(tmp) / "storage.img"
        path = Path(tmp) / "volume.img"
        trace = Path(tmp) / "scsi.log"
        data = recovery_image(path, "committed")
        prefix = bytearray()
        suffix = b""
        if partition:
            prefix = bytearray(2048 * SECTOR)
            prefix[450] = 0x83
            struct.pack_into("<II", prefix, 454, 2048, len(data) // SECTOR)
            prefix[510:512] = b"\x55\xaa"
            suffix = b"\xa5" * (1 << 20)
        usb.write_bytes(prefix + data + suffix)
        image = shell_image(root, "/usb-start.sh")
        try:
            install_path(image, "usb-start.sh",
                         b"exec >/dev/console 2>&1\nexec /bin/bash /check.sh\n", 0o755)
            config = f"volume={volume}\ntransport={transport}\n".encode()
            install_path(image, "check.sh", config + GUEST, 0o755)
            image.finish(str(root))
        finally:
            image.close()
        log = boot(root, Path(tmp) / "bootargs.dtb", 64, stop=b"-USB-EXT4",
                   extra_after=b"USB-EXT4-RESTARTS", extra_seconds=10,
                   extra_bootargs="daveos.ext4d_root=0",
                   extra_qemu_args=(
                       "-trace", f"enable=scsi_req_parsed_lba,file={trace}",
                       "-device", "qemu-xhci,id=xhci",
                       "-drive", f"if=none,file={usb},format=raw,id=usb0",
                       "-device", "usb-storage,bus=xhci.0,drive=usb0,removable=true",
                   ))
        print(log)
        if "PASS-USB-EXT4" not in log or log.count("ext4: journal replay complete") != 1:
            raise SystemExit("USB ext4 recovery or restart failed")
        count = re.search(r"wbytes=(\d+)", log)
        assert count and int(count[1]) >= 2 * 196864, "missing client I/O charges"
        disk = usb.read_bytes()
        end = len(prefix) + len(data)
        assert disk[:len(prefix)] == prefix and disk[end:] == suffix
        path.write_bytes(disk[len(prefix):end])
        fs = Ext4Image.open(str(path))
        try:
            assert fs.read_file(fs._dir_lookup(ROOT_INO, "marker"))[0] == b"new\n"
            assert fs.read_file(fs._dir_lookup(ROOT_INO, "last"))[0] == b"acknowledged\n"
            assert not fs._dir_lookup(ROOT_INO, "tmp")
            expected = bytes((i * 19 + (i >> 12)) & 255 for i in range(65536))
            assert fs.read_file(fs._dir_lookup(ROOT_INO, "data"))[0] == expected + b"end"
            journal = fs._phys_of_logical(fs._read_inode(JOURNAL_INO), 0)
            assert struct.unpack_from(">I", fs._ensure(journal), 0x1C)[0] == 0
            check_flushes(trace, fs, len(prefix))
        finally:
            fs.close()


if __name__ == "__main__":
    require_ext4d()
    check(False)
    check(True)
