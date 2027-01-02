# Raspberry Pi 4 Model B (serial console, HDMI0, and wired Ethernet)

DaveOS boots on a Pi 4 via Raspberry Pi firmware → U-Boot → DaveOS, with
`/dev/console` on the **GPIO 14/15 PL011 UART** at **115200 8N1**. Root is
ext4 on **MBR partition 2** of the microSD card. HDMI0 is the micro-HDMI
jack next to the USB-C power connector. HDMI1 is unused.

## Build the SD image

```bash
# Optional: rebuild U-Boot for Pi 4
../daveos-uboot/scripts/build-rpi4.sh
./firmware/sync_uboot_rpi4.sh

bazel build //:rpi4_sd_img
# → bazel-bin/daveos-rpi4.img
```

Host tools: `mtools` (`brew install mtools`). The image builder downloads
Pi firmware blobs from [raspberrypi/firmware](https://github.com/raspberrypi/firmware)
unless you pass `--firmware-dir`.

### U-Boot-only (serial check)

If the full image is silent on UART, flash a card that stops at the U-Boot
prompt (FAT marker file `uboot-only`; U-Boot checks
`test -e mmc 0:1 uboot-only`):

```bash
../daveos-uboot/scripts/build-rpi4.sh
./firmware/sync_uboot_rpi4.sh
bazel build //:rpi4_uboot_sd_img
# → bazel-bin/daveos-rpi4-uboot-only.img
```

`config.txt` sets `enable_uart=1` and `dtoverlay=disable-bt` so the PL011
is routed to GPIO 14/15 (otherwise Bluetooth keeps it). It also leaves
HDMI0 to the firmware (`max_framebuffers=2`, 32-bit pixels,
`hdmi_force_hotplug:0=1`) and does not force an HDMI group or mode, so
the firmware picks the monitor EDID timing. It does not load a vc4-kms
overlay.

## Flash on macOS

Identify the whole disk (not a partition), then write the raw image:

```bash
diskutil list
diskutil unmountDisk /dev/diskN
sudo dd if=bazel-bin/daveos-rpi4.img of=/dev/rdiskN bs=4m status=progress
diskutil eject /dev/diskN
```

Use `/dev/rdiskN` (raw) for speed. Triple-check `diskN` so you do not wipe
the wrong drive.

## Serial console

Wire a **3.3 V** USB–TTL adapter:

| Adapter | Pi 4 GPIO header |
|---------|------------------|
| GND     | pin 6 (GND)      |
| TXD     | pin 10 (GPIO 15 / RXD) |
| RXD     | pin 8 (GPIO 14 / TXD)  |

Do **not** use 5 V TTL.

```bash
# USB–TTL adapter on a Mac:
screen /dev/cu.usbserial-* 115200
# or from another Pi (GPIO UART bridged):
tio -b 115200 /dev/serial0
```

Power the Pi. You should see the U-Boot banner (and, with the full image,
`Hello from DaveOS` then boot messages and `login:`). With the uboot-only
image, U-Boot prints `DaveOS U-Boot-only serial check` and stays at the
prompt.

U-Boot stages `kernel.elf` at `0x10000000` before `bootelf -p` so the
~86 MiB PT_LOAD into `0x80000` does not overwrite the ELF image (and so
the load stays inside Pi 4 LMB-available RAM; `0x43000000` is QEMU-only).

## SD layout

| Partition | Type  | Contents |
|-----------|-------|----------|
| 1         | FAT32 | Pi firmware, `config.txt` (`enable_uart=1`, `kernel=u-boot.bin`), `u-boot.bin`, `kernel.elf` |
| 2         | ext4  | Pi root filesystem (`bazel-bin/rpi4_rootfs.img`) |

## ARM clock

Before SD initialization the Pi kernel asks the firmware for the requested,
maximum and measured ARM rates, SoC temperature and throttling flags. Look
for `rpi4: arm` on serial. `measured_hz` is the actual clock sample, not
the rate requested by software. `temp_mC` is in thousandths of a degree C.
`-1` (or `0xffffffff` for flags) means that reading is unavailable. For
`throttled`, bits 0–3 are current undervoltage, clock capping, throttling
and soft temperature limit; bits 16–19 record earlier events.

The kernel makes at most one request for the firmware's maximum ARM rate,
only if needed, with valid readings, a maximum in the 600–1800 MHz range,
temperature below 80 °C and no active warnings. Firmware retains voltage
and thermal control. `accepted_hz` is the reply; check the `after` sample
and `rpi4: arm exec` during a profiled launch to see what actually ran.
The exec sample follows the `exec:` timing and adds some wall time.

Add `daveos.arm_clock=keep` to the kernel boot arguments to collect the
same readings without requesting a rate change. Missing mailbox replies
disable further clock queries for that boot. QEMU may report a nominal
700 MHz with no measured rate; it cannot validate physical clock changes.

## Cache checks

The serial line `cpu: MMU=on I-cache=on D-cache=on MAIR=ff00` reports
the live EL1 settings. RAM uses write-back caching; peripheral registers
use Device memory. The separate `rootfs: ext4 cache=16384 bulk=16 pages`
line reports a 64 MiB filesystem cache. The SD root reserves at most one
eighth of the frames free at mount and can use less if memory is tight.
Data and metadata writes still go to the SD card immediately. For a
same-kernel comparison, add `daveos.ext4_cache_mb=16` to the boot arguments
to restore the previous 16 MiB limit. The override also works on virtio
disk roots (default 128 pages). It does not change the RAM disk cache.

## AdAstra / SD performance

`/bin/adastra` is ~50 MiB. Startup includes executable reads, dynamic
relocation, constructors and service initialization. The EMMC2 driver negotiates **4-bit /
50 MHz** and uses **ADMA2** when the controller advertises it (QEMU's
`raspi4b` model stays on PIO). Streamed ELF loads read up to 64 KiB per
transfer. Expect `sdhci: ready ... bus=4bit hz=50000000 dma=adma2` (or
`dma=pio` if the DMA self-test fails). The driver probes both identity
and `0xc0000000` EMMC2 DMA aliases against the MBR before enabling DMA.
Measure from `init: exec /bin/adastra` to `init: adastra ready`.

On ext4 root, streamed executables with a page-aligned, non-writable RX
segment of at least 8 MiB can fault in its full pages. Instruction faults
read up to 32 KiB, data accesses up to 64 KiB, in aligned windows. Writable
segments and partial pages remain eager. For GNU-hashed streamed executables,
the kernel looks up symbols in the mapped image on demand instead of copying
the symbol and string tables at exec. While the deferred mapping exists,
ext4 refuses writes, truncation and unlink of that executable. For a
same-build comparison on the Pi:

```sh
export DAVEOS_EXEC_PROFILE=1
unset DAVEOS_EXEC_PAGING
time flight status
time flight status
export DAVEOS_EXEC_PAGING=0
time flight status
unset DAVEOS_EXEC_PAGING DAVEOS_EXEC_PROFILE
```

`exec:` reports microseconds for kernel setup, filesystem reads and
eager mapping excluding reads. `bytes` counts main-file reads only through
kernel setup; `deferred` is the original reserved range, not total I/O
saved. `ld: us` reports dependency and TLS setup, touchmap prefault,
relocation, permissions and exception registration, and constructors.
GNU-hashed binaries should report `linear_probes=0`. AdAstra prefaults
`/etc/adastra.touchmap` before relocation so IFUNC resolvers hit pages
that were read as sequential runs. The loader ignores a touchmap whose
text bounds do not match the current `/bin/adastra` mapping.

For paged loads, `ld: prefault`, `ld: reloc` and `ld: ctors` break down
page fills within each phase. `fills` counts batches, `bytes` includes read-ahead, and `fill`
is the time in microseconds spent fetching and mapping those pages, including
frame allocation (`alloc`) and filesystem reads (`read`). These times are
already included in the phase totals. Use `real` for the full command.

`hits` and `misses` count executable data blocks served by the ext4 cache
and read from the device, respectively, including read-ahead. They exclude
metadata, other processes, and shared libraries. On the standard 4 KiB
image, `misses * 4096` gives the device bytes for that phase. Compare the
two paged runs before switching to eager loading: the number of page fills
can stay the same even when the second run has no cache misses.

### AdAstra boot profile

Create `/etc/profile-adastra` on the root filesystem before boot (remove
it to disable), or build a trial image with profiling enabled in init:

```sh
bazel build //:rpi4_sd_img --per_file_copt='user/bin/init.cc@-DDAVEOS_PROFILE_ADASTRA'
```

Init sets `DAVEOS_EXEC_PROFILE=/bin/adastra` for the child. Unlike `=1`,
this matches only that exact `argv[0]`, so other services don't emit profiles.
After readiness, init copies this launch's `adastra ld:` counters from
`/var/log/adastra.log` to the console. `init: adastra us total=` measures
from just before fork to the readiness notification. `to_entry` ends at
the linker's handoff timestamp; `entry_to_ready` includes the last timestamp
write and service initialization. The console replay is outside the total.

DaveCC groups names needed by the dynamic linker and places generated C++
initializers together. To test these changes, install the **relinked binaries**
on ext4. Replacing only `kernel.elf` cannot change their layout. The handoff
timestamp comes from `/lib/ld-daveos.so` on that filesystem.

The kernel loads `/lib/ld-daveos.so` from the ext4 root. It does not embed
a copy of the interpreter or any other userspace file. Replacing
`kernel.elf` on the FAT partition leaves userspace unchanged; write a new
root filesystem to update the interpreter or the programs.

On Apple Silicon, `bazel build //:kernel //:rootfs_img` followed by
`python3 tools/test_exec_startup.py` runs both modes against AdAstra
on separate disposable QEMU/HVF disks with 16 and 64 MiB caches.

## HDMI

HDMI0 is the micro-HDMI jack next to the USB-C power connector. On service
boots Flight runs `/sbin/drvd ramfb /sbin/ramfbd` without a boot argument.
The driver chooses the mode, owns the pixel surface and serves `/dev/fb0`.
The kernel validates VideoCore replies and copies updates to the private
firmware buffer. Non-service and safety builds retain the module driver.
Update the kernel **and** root filesystem together. davewm opens `/dev/fb0`,
draws a login panel, and after a successful login starts
`/bin/dave-terminal` as a shell for that user. The serial getty on
`/dev/console` stays up.

A USB keyboard or mouse in the USB-A ports is delivered to davewm
through `/dev/input/event0` and does not go to the serial getty. The
kernel programs the BCM2711 PCIe bridge and handles VL805 firmware.
On normal microkernel builds `xhcid` polls with the PCI interrupt masked,
using low-memory, cache-maintained DMA buffers and PCI bus addresses.
`usbd` enumerates root and hub ports; `usbhidd` and `usbstoraged` claim
interfaces. PCI DMA is **unisolated**. Verify the keyboard, mouse, hub
hotplug and a disposable USB disk on the board after updating both images.

Pi safety has no enforcing PCI IOMMU. With services enabled the same four
processes should stay idle: check for one `xhci: PCI bus mastering denied`,
stable PIDs, no `/dev/sda` and a responsive serial login. This denial happens
before bridge setup. Use serial input; a cross-build alone cannot verify it.

The firmware picks a timing at boot. `ramfbd` keeps a listed framebuffer
size (including 4K), prefers the monitor's native mode when the firmware
size is unlisted, and falls back to 1920×1080 if neither is usable.
Resizing the framebuffer does not change the HDMI timing. A memory-only
surface remains available if the kernel cannot validate a scanout.

To check a service image on hardware:

1. Boot with a monitor on HDMI0. Look for `davewm: fb` with `flags=0x16`
   (BCM2711, mailbox and live scanout), the login panel and the startup
   chime on an audio-capable monitor. Check `/dev/pcm0` and that Wi-Fi
   still comes up. A memory surface alone is not a successful HDMI test.
2. Build `//user/services:ramfb_test` and copy `bazel-bin/user/services/ramfb_test`
   to the Pi as `/tmp/ramfb_test` with execute permission. From the serial
   console as root, run `/tmp/ramfb_test hdmi $(pidof ramfbd) $(pidof davewm)`.
   This temporarily stops the compositor, kills the display driver, checks
   old descriptors, changes the mode to 640×480 and back, then resumes the
   compositor. Run on a test system; use `kill -CONT $(pidof davewm)` if
   interrupted while the compositor is stopped.
3. Confirm that the same compositor repaints the desktop, pointer input
   works and audio still plays. Repeat with a 4K monitor if available.
   QEMU tests exercise the service and synthetic EDIDs, not VideoCore.

## Wired Ethernet

The built-in `bcmgenet` driver uses the 4B's onboard GENET v5 controller
and external Broadcom PHY as `eth0`. It reads the firmware MAC from the
device tree or the MAC registers. It does not require `insmod`. The Pi
image omits `virtio_net.ko`, the QEMU static address fallback, and FTP
and Telnet autostart. Dropbear `sshd` still autostarts on port 22
(`-F -E -R -B`: delayed host keys under `/etc/dropbear`, blank passwords
allowed to match `/sbin/login`).

## Wi-Fi (CYW43455)

Onboard Wi-Fi uses the mmcnr SDIO host at `0xfe300000` and the FullMAC
firmware under `/lib/firmware/brcm/` (`brcmfmac43455-sdio.bin`, the Pi 4
NVRAM `.txt`, and `.clm_blob`). Credentials go in `/etc/wifi.conf` on the
ext4 root (partition 2). For local builds, put named networks in
`etc/wifi.conf.local` (gitignored); `bazel build //:rpi4_sd_img` copies
that into the image when present. `default=` is the network auto-join
uses. Put a profile name in `etc/wifi.select` (also gitignored) to
override `default=` for that build. Otherwise the image ships
`ssid=CHANGE_ME` / `psk=CHANGE_ME` and skips auto-join. You can also edit
the file on the card after flashing:

```
default=home

[home]
ssid=YourNetwork
psk=YourPassphrase

[cabin]
ssid=OtherNetwork
psk=OtherPassphrase
```

Permissions should be `0600`. The `network` subsystem runs
`/sbin/dhcp --stay eth0`, `/sbin/wifi --stay`, `/sbin/dhcp --stay wlan0`,
and `/sbin/ntpdate -s --retry 30 --stay`.
Those processes retry for about 45 seconds (the two DHCP clients share UDP
port 68, and wlan0 may not be associated yet), then stay up until the
subsystem stops. After editing the file:

```sh
flight stop network
flight start network
/sbin/ifconfig wlan0
```

`sshd` does not depend on `network`, so that restart leaves an SSH
session up.

Manual join, without FlightDirector:

```sh
sudo /sbin/wifi
# or: sudo /sbin/wifi cabin
# or: sudo /sbin/wifi 'YourNetwork' 'YourPassphrase'
/sbin/wifi list
sudo /sbin/dhcp wlan0
/sbin/ifconfig wlan0
```

SDIO transfers of 256 bytes or more use a BCM2711 DMA channel (DREQ 11). The
driver checks DMA against PIO in chip RAM before loading the firmware and
prints `cyw43455: sdio dma`, or `sdio pio` if the check fails. A later
`sdio: dma failed` means the engine stalled and the bus went back to PIO.

Serial markers: `sdio: bus ready`, `cyw43455: wlan0 …`, then either
`associated …` or `CHANGE_ME; skip join`. QEMU's `raspi4b` model does not
emulate the CYW43455.

When upgrading from the shared QEMU rootfs, use the **full SD image**
after backing up any files on the card. Replacing `kernel.elf` alone
leaves the old FlightDirector services and DHCP client on partition 2.

Connect the Ethernet cable before boot. On serial, look for `bcmgenet: PHY`,
`bcmgenet: eth0` with a MAC address, and `bcmgenet: eth0 link up` with
speed and duplex. Login does not depend on having a link. FlightDirector
runs DHCP once at startup; after login, check the assigned address:

```sh
/sbin/ifconfig eth0
cat /etc/resolv.conf
```

Ping the gateway shown by `ifconfig` with `ping <gateway-address> 1`.
If the cable was connected late or the lease needs refreshing, run
`sudo /sbin/dhcp eth0` and check again. DHCP updates the nameserver only
if `/etc/resolv.conf` starts with `# Managed by /sbin/dhcp`. Remove the
marker to keep a manual resolver configuration.

QEMU's `raspi4b` model does not implement GENET. It can check boot without
the NIC, but link negotiation and packet transfer need the physical board.

## Baud rate

The kernel programs the PL011 for **115200** from `BOARD_UART_CLK_HZ`
(48 MHz on Pi 4). `stty 115200` (and other rates) updates the hardware via
`TCSETS` / `c_ospeed`.
