# Wi-Fi SDIO / SSH bulk-copy handoff

**Updated:** 2026-12-31
**Workspace:** `~/daveos`, branch `microkernel-experiment`
**Compiler:** `~/c_compiler` via `local_path_override`
**Pi:** `192.168.86.40`, SSH as `root` with `-o UserKnownHostsFile=/dev/null`

## Current service path

With `kernel_services` and `kernel_wifi`, Pi 4 Flight runs `wifid` as
NETNIC 1 alongside GENET on NETNIC 0. `wifid` loads the firmware, speaks
SDPCM/BDC and handles association, WPA and rekeys. `/sbin/wifi` still uses
`WLAN_JOIN`; the kernel forwards the credentials on the private request
channel, never the Ethernet pair. Only `wifid` can issue the Pi SDIO ioctl.
The non-service build keeps the built-in driver.

The bus already supports BCM system DMA and a PIO fallback. A regular RX
poll starts with one 64-byte PIO read. For associated data with an aligned
Ethernet header in that block and a padded tail of at least 256 bytes,
`wifid` acquires a Subspace publisher lease. The kernel checks the live NIC
and NET generation, publisher-owned slot and range, then DMAs the F2 tail
into the pinned payload. After cache invalidation `wifid` copies the Ethernet
prefix (typically 48 bytes) and publishes just the Ethernet length.
Control, EAPOL, short frames and unsuitable slots use scratch buffers.
No FIFO retry follows an issued command. Unconfirmed DMA shutdown revokes
the endpoint and pins the old pair until reboot.

## Remaining Pi 4 checks

1. Verify firmware load, a real `wlan0` MAC, WPA join and DHCP with Ethernet
   also up. Check that boot with missing firmware still brings up Ethernet.
2. Receive large packets and look for `wifid: first SDIO RX DMA into Subspace
   lease completed`. The older `cyw43455: sdio dma` message only confirms
   the bounce-buffer self-test. Verify file contents and repeat the raw TCP
   and SSH measurements below. QEMU tests the framing and actual Subspace
   channels with a simulated transfer, not cache coherency or throughput.
3. From serial or Ethernet, stop `wifid` during traffic. Confirm `drvd`
   replaces it without disrupting `eth0` or restarting `netd`. After the
   new `wlan0` appears, rerun `/sbin/wifi` then `/sbin/dhcp wlan0`; the
   existing `--stay` clients wait after success and do not detect replacement.
   Restart `netd` separately and verify both links resume on fresh pairs.

## Historical baseline (before block-mode RX and DMA)

The observations and code excerpts below describe the old PIO build only.
They are not measurements of the service implementation.

### Original goal

SSH bulk copy to the Pi is unusable, and a large copy can stall the
desktop. Find the limiter and fix the Wi-Fi SDIO path so bulk receive is
no longer PIO-bound.

The live SSH address is `wlan0`. `eth0` has no IPv4 on this boot. Root is
kernel ext4 on the SD card. Userspace ext4 is not on this path.

## Measurements (Pi 4, 2026-12-30)

| Path | Rate |
|---|---|
| SSH upload to `/dev/null` | 21 KiB/s |
| SSH upload to `/tmp` (tmpfs) | 19 KiB/s |
| SSH upload to `/root` (ext4) | 14.5 KiB/s |
| SSH download | 178 KiB/s |
| Raw TCP Mac → Pi (`nc` to `/dev/null`) | 24–31 KiB/s |
| Loopback TCP on the Pi | ~1 MiB/s |
| Local `cp` onto ext4, 256 KiB | ~280 KiB/s |
| Local `cp` onto tmpfs, 256 KiB | ~9 MiB/s |

A 256 KiB SSH copy is already slow when the destination is `/dev/null`,
so Dropbear and the disk are not the first bottleneck. Raw TCP receive
is in the same range. Loopback is about 30 times faster, so the kernel
TCP stack can move data. The Wi-Fi receive path cannot.

`scp` to the guest fails because there is no sftp-server. Copy with:

```bash
ssh -o UserKnownHostsFile=/dev/null root@192.168.86.40 'cat > /tmp/file' < local
```

`/bin/flight status` hangs SSH. Do not run it.

### Original bottleneck: PIO, 64-byte CMD53 at a time

The CYW43455 talks 4-bit SDIO to BCM2711 `mmcnr` at `0xfe300000`.
`kernel/dev/sdio_bus.cc` reports `sdio: bus ready, 4-bit @ 25 MHz`.

Receive is polled every 10 ms from the timer IRQ:

```1690:1698:kernel/dev/cyw43455.cc
void service(uint64_t now_ns) {
  if (!fw_loaded || wlan == nullptr) {
    return;
  }
  if (now_ns < next_poll_ns || fg_depth > 0) {
    return;
  }
  next_poll_ns = now_ns + 10000000; /* 10 ms */
  drain_rx();
}
```

`drain_rx()` reads at most 16 frames per poll. Each frame is pulled with
`f2_read_frame()`, which always starts with a 64-byte byte-mode CMD53
and then continues in 64-byte chunks:

```873:905:kernel/dev/cyw43455.cc
KStatus f2_read_frame(uint8_t* buf, uint32_t cap, uint16_t* out_len) {
  ...
  if (auto st = SdioBus::cmd53_read(2, 0, buf, kBlockSize, false); !st) {
    return st;
  }
  ...
  while (got < need) {
    uint32_t chunk = need - got;
    if (chunk > kBlockSize) {
      chunk = kBlockSize;
    }
    ...
    if (auto st = SdioBus::cmd53_read(2, 0, dst, chunk, false); !st) {
```

`kBlockSize` is 64. A full TCP segment therefore takes about two dozen
SDIO transactions.

Transmit already uses one block-mode CMD53 per frame when the padded
length is a multiple of 64:

```851:858:kernel/dev/cyw43455.cc
KStatus f2_write(const uint8_t* data, uint32_t len) {
  ...
  /* One block-mode CMD53 per frame, as brcmfmac does. */
  if ((len % kBlockSize) == 0 && len / kBlockSize <= 511u) {
    return SdioBus::cmd53_write(2, 0, data, len, true);
  }
```

That matches the measurement: download is several times faster than
upload.

Every CMD53 takes `IrqSave` and busy-waits in PIO
(`kernel/dev/sdio_bus.cc` `cmd53_xfer()` / `transfer_pio()`). The CPU
polls buffer-ready bits and copies 32-bit words through `BUF_DATA`.
That is enough to make the desktop hitch while a copy is running.

### Secondary costs in the baseline

These are real, but they are not why SSH upload to `/dev/null` is
21 KiB/s.

1. **TCP receive copies one byte at a time.**
   `TcpSock::copy_rx_out()` in `kernel/net/tcp.cc` calls
   `UAccess::copyout()` once per byte. That is why even loopback only
   reaches about 1 MiB/s. Send already uses bulk `copyin()` of up to
   one MSS.

2. **Kernel ext4 write-through journal.**
   Each `Ext4Fs::write()` takes `fs_lock_` and a `JournalScope`. Commit
   writes the journal, checkpoints home blocks, and writes through to
   the SD card. A 256 KiB write onto ext4 takes about 0.94 s. An 11 MiB
   `/bin/bbc` install plus `md5sum` stalled the Pi. SSH upload to ext4
   was 14.5 KiB/s versus 21 KiB/s to `/dev/null`.

Userspace SquashFS / the planned userspace ext4 service is not involved.
Root is still kernel ext4. Do not hand this bug to the userspace
filesystem agent.

## Reproduce

Pi must already be associated on `wlan0`. Do not run `/bin/flight status`.

```bash
# SSH upload to nowhere: isolates the receive path from the disk
dd if=/dev/zero of=/tmp/ssh_bw_256k bs=1024 count=256
ssh -o UserKnownHostsFile=/dev/null root@192.168.86.40 'cat > /dev/null' < /tmp/ssh_bw_256k

# Raw TCP receive. DaveOS nc exits immediately if stdin is EOF, so hold it open:
# on the Pi:
#   sleep 25 | /bin/nc -l -p 9997 > /dev/null
# on the Mac:
#   nc 192.168.86.40 9997 < /tmp/ssh_bw_256k

# Loopback on the Pi:
#   sleep 15 | /bin/nc -l -p 9996 > /dev/null &
#   cat /bin/dd | /bin/nc 127.0.0.1 9996
```

DaveOS `/dev/zero` does not exist. Use an existing file such as `/bin/dd`
for on-Pi copies.

## Build

DaveOS builds only with DaveCC. For a Pi image:

```bash
arch -arm64 /opt/homebrew/bin/bazel build //:rpi4_sd_img
# → bazel-bin/daveos-rpi4.img
```

The user flashes the card. Do not flash unless asked.
