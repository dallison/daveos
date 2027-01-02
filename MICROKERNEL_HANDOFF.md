# Microkernel Experiment Handoff (`microkernel-experiment`)

Branch: `microkernel-experiment` (branched off `main` at `f98bccd` "Add microkernel exploration TODO").
The checked-in `daveos_config.bzl` enables `kernel_services`, `kernel_tcp`, `kernel_udp`, `svc_netnic` and `svc_netd`. Build kernel, drivers and rootfs together: the service protocol is now **v8**.

`MODULE.bazel` pins Phaser's standalone `phaser-protoc` generator and AdAstra main with Unix sockets and YAML support. A sibling Phaser checkout is no longer needed. AdAstra's own RPCs still use protobuf. Use a DaveCC checkout with `std::istreambuf_iterator<char>` support (regression `1129_istreambuf_iterator.cpp`).

Flight reads every file under `/etc/flight`. The image flattens `etc/flight/{computes,core}` and board-specific overrides into that directory; `etc/flight/services.bzl` generates the selected driver graphs. Replace the old `.pb.txt` files when upgrading an existing root, or Flight will see duplicate definitions.

Long-running autostarts use `notify: true`. Link `//user/lib/adastra:notify` and call `adastra_notify_ready()` after local setup, before forking workers. `getty` signals from the first console session and `drvd` delegates to the driver. Network readiness does not require an AP, lease or clock sync. On a serial boot, the desktop and X server report idle readiness without a framebuffer. Module loaders are gated by exit; the manual `fbterm` sleep placeholder does not notify. Build `//user/lib/adastra:notify_test` alongside the QEMU kernel and rootfs, then run `python3 tools/test_adastra_notify.py` to exercise the full dependency graph with the real login prompt.

Use `ps -e -o user,pid,ppid,comm` to distinguish each root supervisor (`drvd:netd`, for example) from its driver (`netd` as `drv-net`). Supervisor names are limited to 15 bytes; `inputd`, `usbstord` and numbered `virtnetd:N` are short forms. `pidof netd` still selects only the driver. The binding determines the locked account, not the executable: NIC slots 0–3 use `drv-nic0` through `drv-nic3`. `etc/driver_accounts.bzl` generates the stable IDs and guest account entries. The default QEMU image merge adds missing driver accounts and rejects local ID conflicts.

**Start here:** QEMU runs the NIC, network stack, framebuffer, sound, virtio-input, USB stack and loop services under Flight, and boots the [userspace root ext4 + virtio-blk](#userspace-root-ext4) by default (`daveos.ext4d_root=0` for kernel recovery). The kernel retains PCI authorization and reset, DMA and IRQ grants, the shared input event ring and the block proxy. SquashFS and [writable ext4 on secondary RAM images or USB disks](#e3-userspace-ext4) are separate opt-in mounts.

## Phase F: remaining driver work

1. **Multiple NICs:** one `netd`, independently supervised NICs. For a second QEMU `virtio-net-device`, run `/sbin/drvd netnic:1 /sbin/virtionetd &` and then `/sbin/dhcp virtio-net1`. `netnic` and `netnic:0` are the same binding. Instances 0–3 follow QEMU device order (descending matching MMIO slot), not process start order. Pi 4 uses GENET at instance 0 and CYW43455 at instance 1. This is driver restart support, not physical hotplug.
2. **Wi-Fi hardware validation:** Pi 4 Flight starts `/sbin/drvd netnic:1 /sbin/wifid` when `kernel_services` and `kernel_wifi` are enabled. Firmware, SDPCM/BDC, association and WPA run in `wifid`. The kernel mediates the SDIO host and programs DMA. Verify direct receive, rejoin and Ethernet continuity on a Pi; see [Wi-Fi handoff](WIFI_HANDOFF.md).
3. **Pi 4 HDMI0 hardware validation:** service boots now run `ramfbd` instead of `hdmi.ko`. Check HDMI0 timing, visible output, audio, mode changes and display recovery [on the Pi](docs/rpi4.md#hdmi). Pi 5 PHY bring-up is separate.
4. Validate VL805 polling, USB hotplug and safety denial on Pi hardware, then tackle Pi SD storage. A separate VirtIO-PCI migration would be required to put QEMU's current VirtIO-MMIO drivers behind the PCI IOMMU.

## DMA isolation and service copies

QEMU launchers now set `iommu=smmuv3`, `-global arm-smmuv3.stage=2` and `daveos.iommu=smmuv3` together. The minimal DTB does not describe the PCI route. Look for `iommu: SMMUv3 enforcing PCI only` and, on USB enumeration, `iommu: attached PCI sid=...`. The only current PCI bus master is xHCI. Its domain contains controller-owned pages, not the storage daemon's address space. Restarting `usbstoraged` does not revoke the shared keyboard/controller mappings. An incompatible advertised SMMU blocks bus mastering; a normal boot with no advertised route logs unisolated DMA.

VirtIO-MMIO, Pi PCIe, GENET, SD and SDIO Wi-Fi do **not** have this isolation. See [DMA policy](docs/safety.md#dma-isolation-depends-on-device-routing). DaveCC built QEMU and Pi 4 service, monolithic and safety kernels. Runtime checks used disposable QEMU guests, including headless and HDMI Flight startup. Pi hardware checks and performance measurements remain pending.

The [copy audit](docs/service-copies.md) counts each payload transfer. `netd` still snapshots writable peer RX slots before parsing. IPv4 and IPv6 now pass borrowed headers and fragment payloads directly to the destination writer. A capture socket takes its own copy from those sources, never from a published slot. Deferred UDP, TCP retransmission and loopback retain owned storage.

The [direct-peer benchmark](docs/service-copies.md#reproduce-the-tx-comparison) counted 32.6% fewer copied bytes with full frames. Median QEMU/HVF results across five boots: 16.0 → 10.7 µs CPU/frame and 61,945 → 92,605 frames/s versus the former `FrameBuf::copy` path. This includes removing its byte loop and is not an end-to-end network result.

## Userspace root ext4

This section describes the default, `kernel_ext4 = False`. With `kernel_ext4 = True` the kernel's virtio-blk and ext4 drivers own the root, `mount -t ext4` handles secondary volumes, and `ext4_boot`, `/sbin/ext4d` and `svcext4` are not built in. USB volumes hold an exclusive claim on their disk generation. See [the configurator guide](docs/configurator.md#ext4-in-the-microkernel); test with `tools/test_kernel_ext4.py`.

From the repo root, run `bazel build //:qemu_cmd && bazel-bin/qemu_cmd.sh` or `bazel build //:qemu_window && bazel-bin/qemu_window.sh`. On QEMU service builds, `daveos.mode=shell` boots the userspace `virtioblkd` + `ext4d` root by default. Pass `--kernel-root` (or `daveos.ext4d_root=0` in a custom DTB) to boot the kernel ext4 root explicitly for recovery.

- The kernel skips virtio-blk probing, filesystem probing and formatting. A static, resident ELF starts as PID 1 and forks `virtioblkd` (`drv-blk`, mediated MMIO, DMA grants and an IRQ eventfd) and `ext4d` (`drv-ext4`, the same journaled filesystem as `/sbin/ext4d`). Both drop privileges after binding, before serving requests. No on-disk loader, library or executable mapping is needed to service a page fault.
- PID 1 hands the unregistered disk to the service through an exclusive grant, mounts `/` and execs `/sbin/init`. Check `init: adastra ready` and `/dev/vda / svcext4` in `/proc/mounts`. `/dev/vda` is a label, not an available raw node. `/dev`, `/tmp`, `/run`, proc, sysfs and cgroup2 are local. The resident service also handles secondary `svcext4` mounts; **do not start another ext4d**. Use independent RAM or USB sources, never an image on the service root.
- Private file faults and streamed executable text use bounded `FsRead` replies. The kernel keeps the frames, checks mapping identity, permissions and offset after I/O, and blocks writes/truncation of leased executable text. User buffer copies occur outside the endpoint lock because they can themselves fault through ext4d. Service reads don't report kernel ext4 cache hits or misses. Live regular-file vnodes on writable service mounts are deduplicated by inode so `MAP_SHARED`, `pread`/`pwrite`, `ftruncate`, `msync`, `fsync` and `munmap` share one coherent page cache with writeback.
- Failed root startup stops without an automatic remount, formatter or fallback. Loss of the resident driver leaves old handles dead (`EIO`); PID 1 reports that a reboot is required. For recovery, explicitly boot a copy of the same **valid** disk without the flag. Don't use the default kernel's legacy format path to diagnose damaged media. Pi SD and physical power-loss behavior are untested.

## Userspace networking and QEMU drivers

- **Stack ownership:** `kernel_services` excludes `kernel/net/{ipv4,ipv6,tcp,udp}.cc`. `netd` owns routing, source selection, ARP/NDP, ICMP, echo requests, fragmentation/reassembly, loopback, TCP, UDP and AF_PACKET capture. `kernel_tcp`, `kernel_udp`, `kernel_ipv6` and `kernel_packet` still select capabilities. `svc_netd` controls autostart, not fallback. Without services, the built-in stack is used.
- **Frame path:** `netd` passes the `nic_generation` from `NET_LINKS` to `NET_PEER` for a private pair of Subspace channels per NIC. GENET and virtio copy between their DMA buffers and those channels; eligible Wi-Fi RX tails go directly to leased slots. `netd` has no DMA grant. Replacing one NIC retires only its pair. Replacing `netd` retires all pairs. For built-in and module NICs, `service_transport.cc` bridges raw frames with a device cookie, using a bounded ingress worker for IRQ callers. Direct and local traffic report batched counts for sysfs.
- **Interfaces:** `netd` applies NETIF and rtnetlink changes, maintains the working link table and checkpoints settings in the kernel's device registry for queries and restart. The kernel seeds `lo` before the boot-time rtnetlink self-check. A `netd` restart keeps the DHCP lease but discards neighbors and fragments. Removing the NIC discards the checkpoint; rerun DHCP after a NIC restart. Only initial-namespace traffic reaches physical devices or packet capture. Private namespaces support isolated UDP loopback.
- **Sockets:** `netd` processes local frames through a bounded queue, not recursive TCP callbacks. Neighbor resolution for UDP and ping retains bounded, cancellable requests while other traffic continues. TCP recovers dropped frames through retransmission. `NET_DELIVER` confirms successful receives before dequeue, even for empty datagrams. `netstat` requests bound UDP rows; TCP snapshots do not enumerate `netd` sockets.
- **Restart:** `/sbin/drvd net /sbin/netd` publishes a generation only after attaching its Subspace channels. Driver death wakes old sockets with hangup/error; I/O fails with `EIO`. New TCP and UDP opens fail until the replacement calls `NET_START`. Flight starts `net_services` before DHCP. When testing manually, stop the dependent Flight services before `net_services` so it releases the bindings. Keep Flight's `hdmi` dependency on `getty`: otherwise stopping the last network client can also stop the console.
- **Display:** `ramfbd` manages modes, pixels, fill and blit behind `/dev/fb0`. A dead endpoint reports `POLLHUP` and stale I/O returns `EIO`; `davewm` reopens and repaints. Pi 4 starts unconditionally. The daemon chooses the mode from EDID and firmware dimensions. The kernel owns mailbox transactions, validates the scanout against reserved VideoCore memory and copies dirty ranges to the firmware pitch. Non-service and safety configurations retain the module driver.
- **QEMU display:** `//:qemu_window` supplies `daveos.hdmi=1` and `-device ramfb`. Without the device, display-enabled boots use a memory surface. Without the bootarg, the daemon signals ready without publishing a framebuffer. The kernel mediates fw_cfg and retains one 33.75 MiB maximum-sized scanout after first use because QEMU does not fence its previous display surface.
- **Sound:** Flight's `sound` subsystem autostarts `/sbin/drvd virtio-snd /sbin/virtiosndd` on QEMU service builds. When `-device virtio-sound-device` is attached, `virtiosndd` drives it over mediated virtio-mmio, zero-PA DMA grants and an IRQ eventfd behind `/dev/pcm0` (48 kHz stereo S16LE). On headless boots without the device, `virtiosndd` signals ready and returns `ENXIO` without respawning. Verified by `tools/test_virtiosnd_service.py`.
- **Input:** On non-safety QEMU service builds Flight starts `/sbin/drvd virtio-input /sbin/virtioinputd`. `//:qemu_window` uses `virtio-keyboard-device` and `virtio-tablet-device`; substitute `virtio-mouse-device` for relative motion. Non-service and safety launchers retain USB. Without VirtIO input the daemon stays idle. `usbhidd` and `virtioinputd` contribute independently to `/dev/input/event0`.
- **Input lifetime:** Class 12 probes up to four modern virtio-input devices at startup. Each uses two DMA queues and an IRQ eventfd. Only input slots allow register writes and IRQ attachment. The daemon translates Linux keycodes to HID usages, shares the USB text mapping, repeats held keys and normalizes tablet axes to 0–32767. `INPUT_EVENT` submits a checked event to the kernel's `/dev/input/event0` ring. Readers keep their descriptors on restart; shutdown releases held keys and buttons without cancelling concurrent USB presses. No hotplug or keyboard LED updates yet.
- **USB:** With `kernel_services` and `kernel_usb_xhci` both boards use Flight's `usb` graph, including safety builds. `xhcid` (211) runs xHCI, `usbd` (212) enumerates ports and hubs and assigns exclusive interfaces, `usbhidd` (213) translates HID, and `usbstoraged` (206) runs BOT/SCSI. Only `usbd` connects to the other three, over separate generation-scoped Subspace pairs. `online` means event loops are running, not that a device is present. The shell's first `login: ` prompt releases the deferred grant. Only monolithic kernels use built-in xHCI and the optional storage module or safety builtin.
- **USB recovery:** Missing controllers and permanent policy denials leave the drivers idle. Safety requires enforcing SMMUv3; Pi safety denies before PCI setup. Each safety supervisor permits five automatic replacements per start. Inspect logs before `flight stop usb` then `flight start usb`. An unconfirmed controller stop quarantines DMA until reboot. See [DMA policy](docs/safety.md#dma-isolation-depends-on-device-routing).
- **USB media:** the exclusive claim covers the first transparent SCSI bulk-only interface, LUN 0, 512-byte sectors, READ/WRITE(10), up to 32 KiB per command. `/dev/sda` and DOS primary partitions support raw I/O, `BLKRRPART`, `BLKFLSBUF` and `fsync`. Reopen and remount after storage, bus or controller replacement or unplug. Old handles fail with `EIO`; never assume an interrupted write did not reach the disk. Storage-only restart does not reset HID. **`usb_demo` overwrites the partition table and data.** Use `tools/test_usb_service.py` with its disposable 16 MiB disk.
- **Loop:** Flight starts `/sbin/drvd loop /sbin/loopd` on non-safety QEMU service builds with loop devices enabled. Wait for `flight status` to show `loop` online. As root, use `/sbin/losetup /dev/loop0 /disk.img` for a regular ext4 file or substitute `/tmp/image` for a RAM file. With `squashfsd` running, mount a SquashFS image via `/sbin/mount -t svcfs /dev/loop0 /mnt`. Unmount before `/sbin/losetup -d /dev/loop0`. Only the recovery root permits built-in ext4 mounts, including automatic attachment of regular images.

Build the test inputs with DaveCC from the repo root:

```sh
bazel build //:kernel //:kernel_rpi4 //:rootfs_img //user/services:all \
  //kernel/modules/virtio_net:virtio_net_ko //kernel/modules/svcbench:svcbench_ko \
  //kernel/modules/hdmi:hdmi_ko //kernel/modules/usb_storage:usb_storage_ko \
  //kernel/modules/gpio:gpio_ko //kernel/modules/i2c:i2c_ko //kernel/modules/spi:spi_ko
```

Run the following with Python 3:

- `python3 tools/test_multi_nic.py` — synthetic SDIO tails into real Subspace leases across two NET generations (`wifi_rx_test`), rejection of Wi-Fi operations on virtio, two SLIRP subnets, reverse driver startup, duplicate and absent bindings, independent DHCP and gateway pings, stack and driver crashes, descriptor cleanup, and removal of one NIC during neighbor resolution on the other.
- `python3 tools/test_peer_copies.py` — interleaved staged and split TX over the same private channels, with byte checks, invalid publication, slot reuse and NET replacement.
- `python3 tools/test_tcp_service.py` — IPv4/IPv6 loopback, DHCP with netd running, binary payloads in both directions through SLIRP, blocking/nonblocking connect, `SO_ERROR`, keepalive capture, interrupted `read`/`recvfrom`, crash and restart. With `kernel_services` off the test checks kernel TCP instead. IPv6 external traffic is not covered.
- `python3 tools/test_udp_service.py` — IPv4, IPv6 and mapped loopback, empty and truncated datagrams, 65,507-byte payloads, connected peer and interface filtering, actual DHCP, fragmented traffic to a host peer, namespace isolation, `netstat`, cancelled empty receives and restart without fallback. Configure `fec0::15/64` once and ping SLIRP's `fec0::2` before and after restarting `netd`. Require external traffic without another DHCP exchange, capture ARP in both directions, ping the IPv4 gateway and both loopbacks, and run loopback during an unanswered lookup. With services off it checks kernel loopback.
- `python3 tools/test_ramfb_service.py` — synthetic EDID and CTA mode selection, headless boot, QEMU scanout and memory-only display, mode changes, clipping, offset I/O, stale descriptors and compositor repaint after driver restart. This does not exercise the Pi mailbox.
- `python3 tools/test_pointer_service.py` — moves a tablet pointer over the login screen and over scrolling terminal output, and compares QEMU screendumps to check that nothing is left behind.
- `python3 tools/test_virtioinput_service.py` — QMP keyboard, mouse and tablet events, repeat, blocking reads, held-key and button cleanup on process death, queue wrap after restart, headless startup, stop and endpoint grant checks.
- `python3 tools/test_usb_service.py` — identities, deferred enumeration, partition rescan, flush, readback, keyboard, individual driver death, hotplug, graph restart, unauthorized grants and quarantine. Checks stage-1 rejection and the exact SID/address of an unmapped ERST read. Without translation, normal builds exercise compatibility and safety builds require denial. Safety also exercises the restart budget. `tools/test_adastra_restart.py` checks all four idle drivers without a controller.
- `python3 tools/test_loop_service.py` — RAM and ext4 grants, hard links, shared mappings, multi-request I/O, short sectors, driver restart and stale descriptors on both roots. Also checks persistence across boots, a detached secondary volume, nested SquashFS reads and explicit and automatic mount cleanup.
- `python3 tools/test_ext4_usb.py` — writable userspace ext4 on a disposable whole USB disk and MBR partition, including SCSI flush ordering and independent restarts of both drivers.
- `python3 tools/test_ext4_root.py` — disposable service root, two cold starts, paged and eager Flight, private mapping I/O, nested secondary volume, driver loss, explicit kernel recovery and rejection of an invalid journal.
- Regressions: `tools/test_services.py`, `tools/test_adastra_sockets.py`, `tools/test_adastra_restart.py`, and `tools/test_ext4_recovery.py` both with and without `--service`. Pi 4 verification is cross-build only.

### v8 build and recovery notes

Use DaveCC with the qualified function parameter lookup fix (`cxx_testsuite/tests/exec/1128_qualified_namespace_function_parameters.cpp`). In an out-of-namespace definition such as `Ipv4::set_ifconfig`, DaveCC must resolve `IfConfig` in the function's namespace.

GENET and virtio allocate separate RX and TX DMA pools before attaching the peer channels. MMIO and DMA grants reserve their address ranges in the process VMA list. On shutdown, the kernel revokes device access and quarantines DMA pages if the device fails to stop. Wi-Fi gets no general DMA or MMIO grant: the kernel pins the exact peer during synchronous F2 receive and retains it until reboot if DMA cannot be stopped. The builtin Ethernet bridge is never a DMA target.

### v8 verification

DaveCC built the QEMU and Pi 4 kernels, QEMU rootfs and service binaries with `kernel_services` on and off. The namespace regression ran successfully with the AArch64 interpreter under C++26 and optimized C++20. `llvm-nm -C` showed both IP engines, TCP, UDP and capture in `netd`. The service kernel's `Ipv4::input` is the raw Ethernet bridge, not an IP parser.

QEMU passed the TCP and UDP tests in both configurations. With services enabled it also passed the service stress and fault tests, NIC restart and module handoff, direct and loopback sysfs counters, AdAstra sockets and Chromium ABI checks. Pi 4 is cross-build only.

The Phase F two-NIC test passed with leases `10.0.2.15` and `10.0.3.15`. Killing `netd` preserved both. Replacing each driver required DHCP only on the replaced link and restored `netd`'s descriptor count.

One AdAstra restart run failed the listener replacement check after killing `netd`. Three immediate retries and a further eight consecutive runs passed without increasing the timeout. Two later QEMU boots (AdAstra and multi-NIC) timed out before fault injection with garbled console output. Virtio console TX now gives each outstanding descriptor separate storage. The two-NIC test and three more AdAstra restarts passed afterward. The original listener failure remains unexplained; the test logs the old and new PIDs and Flight status on failure.

### Earlier verification (30 Dec 2026, before v8)

DaveCC built both kernels, the QEMU rootfs and all service binaries with `kernel_services` on and off. With services enabled, `llvm-nm -C` showed the TCP segment handler and retransmission code in `netd`, not `kernel.elf`. With services disabled, the kernel contained `TcpSock` again. QEMU passed the non-service TCP and AdAstra socket tests, legacy HDMI scanout with `davewm`, and USB module disk I/O and unload.

With the service configuration restored, all tests listed above passed. QEMU rejected both competing modules while the daemons were serving. The USB keyboard still worked after the storage restart. Each service transport completed 1,100 restarts with unchanged `MemFree` and 40,000 fuzzed replies with no corruption. Run the guest tests individually if serial output interleaves: the ext4 test counts exact replay messages as well as checking the guest's pass marker.

## Commits on this branch

1. `afc1dea` — **Phase A & B: Userspace driver services + soft GPIO pilot**
   - `DAVEOS_SYS_SERVICE_BIND`, `ServiceEndpoint`, `PrivateChannel` (hardened kernel end of Subspace channels), Phaser messages (`proto/service.proto`), `/sbin/drvd`, `/sbin/gpiod`, `service_demo`, `tools/test_services.py`.
2. `3ba2d96` — **Dual transport (Subspace / pipe) + read/write payloads up to 64 KiB**
   - `drvd --transport=subspace|pipe` override; per-class default is Subspace.
   - `/dev/svcbench` (`svcbenchd` + `svcbench.ko`) and `tools/test_services.py --bulk` benchmark.
   - QEMU medians: pipe is ~10–15% faster for 1 caller; Subspace is ~15–45% faster with 8 overlapping callers (especially batched).
3. `b2eef54` — **Phase C1: Board-authorized MMIO, IRQ, and mediated DMA grants**
   - `Intc::disable_irq()` for GICv2 and GICv3 (`arch/aarch64/gic.{h,cc}`).
   - `Device-nGnRnE` user page tables (`Pgtable::Leaf::device`, `VMM_MARK_DEVICE`): MAIR index 0, `PXN|UXN`, skipped by `pmm.unref()`, not inherited on `fork()`, rejected by `UAccess`.
   - `HwGrantSet` (`kernel/dev/hw_grant.{h,cc}`): `MMIO_MAP` (full-page dedicated + revocation on shutdown), `MMIO_RW` (mediated sub-page), `IRQ_ATTACH`/`IRQ_ACK` (mask-in-IRQ + EventFd + rearm), `DMA_ALLOC`/`DMA_FREE` (opaque handle + user VA, never raw PA; quarantines pages if quiescence is not confirmed).
4. `98367c6` — **Phase C2: `gpiod` hardware MMIO path for Pi 4**
   - `gpiod` requests `DAVEOS_SERVICE_IOC_MMIO_MAP` (grant 0 = BCM2711 GPIO at `0xfe200000`, 4 KiB on Pi 4). Drives GPFSEL/GPSET/GPCLR/GPLEV/PUP_PDN directly; falls back to `SoftGpioLines` when no grant is present (QEMU).
   - Refuses pins in `DAVEOS_SERVICE_IOC_PINMUX_INFO` with `EBUSY`.
5. `d4de1a0` — **Phase C3: `bootstrapd` static PID 1 supervisor** (removed in 11)
   - `/sbin/bootstrapd` (`user/bin/bootstrapd.cc`), statically linked (no `PT_INTERP`).
   - Opt-in via `daveos.bootstrapd` kernel bootarg; supervises `/sbin/init`, reaps adopted orphans, enforces restart limits (default 5 per 60 s), optional recovery console (`status`/`restart`/`stop`/`start`).
   - Verified by `tools/test_bootstrapd.py` in both hand-run and PID 1 modes.
6. `e568e19` — **Phase C4: Pinmux ownership coordination with I²C/SPI**
   - `kernel/dev/pinmux.{h,cc}` (always built) + kapi exports (`daveos_pinmux_claim/release/reserved`).
   - `i2c.ko` claims GPIO 2/3, `spi.ko` claims GPIO 7–11; Pi 4 board reserves UART0 GPIO 14/15.
   - `DAVEOS_SERVICE_IOC_PINMUX_CLAIM` for userspace drivers (released on `revoke()`).
   - `gpiod` re-checks `PINMUX_INFO` on every mutating request.
   - Mediated RW virtio-mmio slot grant added to `bench` class for Phase D shape testing.
7. `81d2851` — **Phase D1: Socket ABI backend + userspace `netd`**
   - `InetSocketBackend` / `InetSocketProxy`; `/sbin/netd` serves `AF_INET`/`AF_INET6` sockets, with fallback to the in-kernel stack.
   - As committed, `fdtable.cc` tested the wrong config macro, so `netd` was never used and the `service_demo net` passes exercised in-kernel sockets. Fixed in D2; the same tests now go through `netd`.
8. **Phase D2: Userspace NIC drivers with DMA into Subspace slots**
   - `netnic` service class: raw-frame `rx_frames` / `tx_frames` channels. The driver holds 16 publisher leases and the NIC writes received frames straight into them; TX frames are sent from the slot the kernel published. The kernel copies each received frame before parsing it.
   - `/sbin/virtionetd` (QEMU) and `/sbin/genetd` (Pi 4). `daveos.netnic` in bootargs keeps the builtin GENET driver off the hardware.
   - `HwGrantSet::revoke()` locks the driver out, then stops the device (`HwGrantManifest::quiesce`), then frees memory. If the device does not stop, its rings and frame slots stay pinned.
   - Cache maintenance is behind the portable `user/services/dma_sync.h`, implemented per architecture in `user/<arch>/dma_sync.S`.
   - **Not isolation:** a NIC driver can write its own rings and registers, so without an IOMMU it can reach all of memory. It is trusted like a kernel module (`CAP_SYS_MODULE` to bind).
   - Limits: one TX frame outstanding at a time (the subscriber holds one message), and RX is drained from the timer tick.
   - Needs the DaveCC fix for class objects initialized from a glvalue `?:` (test `1126_glvalue_conditional_initializes_local.cpp`); without it `netd` binds to garbage addresses.
9. **Phase D3: Doorbell-driven RX + multi-frame TX + AdAstra boot configs**
   - `ServiceDoorbellDevice::write()` drains `rx_frames` directly on the driver's thread when `virtionetd`/`genetd` rings the endpoint doorbell after publishing a batch of RX frames (removes timer-tick RX polling).
   - `subspace_read_message_keep()` lets `virtionetd` and `genetd` keep up to 16 TX frames in flight simultaneously.
   - Opt-in `svc_netd` and `svc_netnic` toggles in `daveos_config.bzl` launch `netd` and `virtionetd`/`genetd` under AdAstra on boot.
   - Opt-in `svc_bootstrapd` instead supervised them from `/etc/bootstrapd.conf` when `bootstrapd` was PID 1 (`daveos.bootstrapd` bootarg), independently of AdAstra (removed in 11).
10. **AdAstra on Unix sockets**
   - StageZero, Capcom, Flight Director and the `flight`/`fido`/`s0` clients use abstract Unix sockets (`/tmp/adastra.*`) instead of loopback TCP, so AdAstra no longer depends on the `netd` that it starts.
   - Needs the `ResumesBefore` fix in `~/co`: without it, a process launch while more than 16 fds are ready can leave AdAstra spinning in `std::sort`.
   - Verified by `tools/test_adastra_sockets.py`, with and without `svc_netd`.
11. `b9e03a5` — **Early-boot network services + init restart; `bootstrapd` removed**
   - `//etc` generates `/etc/adastra/early_boot.pb.txt`; when `svc_netd`/`svc_netnic` are on, AdAstra early boot launches the NIC driver then `netd` as daemons before FlightDirector autostarts (the matching flight configs share them).
   - `/sbin/init` restarts AdAstra with backoff when it dies, stopping leftover net/netnic `drvd` supervisors and drivers first so their endpoints are free.
   - `bootstrapd`, `svc_bootstrapd`, `/etc/bootstrapd.conf` and the `daveos.bootstrapd` bootarg are removed. Verified by `tools/test_adastra_sockets.py` and `tools/test_adastra_restart.py`.
12. **`net_services` subsystem replaces early boot**
   - `//etc/flight:net_services` (Pi 4: `net_services_rpi4`) runs the NIC driver and `netd`; `network` and `sshd` depend on it. The early-boot config and the separate `netd`, `genet` and `virtionetd` configs from 11 are gone.
   - Drivers tell AdAstra when they are serving, so dependents do not start before them.
   - `/sbin/init` stops every service a dead AdAstra leaves behind, not just the network drivers. `telnetd` and `ftpd` exit when their listener dies instead of spinning on `accept`.
13. **Blocking `netd` sockets**
   - `netd` still answers `EAGAIN` at once, but now sends an unsolicited `SockReady` when a socket may have become readable, acceptable or closed. `InetSocketProxy::until_ready()` sleeps until then and asks again, honouring `O_NONBLOCK`, `SO_RCVTIMEO` and signals. The same notice wakes `poll`, `select` and `epoll`, which had no wakeup before.
   - The wait is in the kernel because a request held open in `netd` would fill the 32-entry request table and hit its 5 s timeout.
   - `sshd`, `telnetd` and `ftpd` exit when `netd` dies under them, and AdAstra starts new ones.
   - The later wire TCP implementation closes the signal race: `TCP_DELIVER` confirms the specific request's copy-out before `netd` consumes stream bytes. A cancelled request leaves them queued.

## Phase E status (30 Dec 2026)

Phase E moves filesystems and block devices to userspace. The plan's steps are:

1. Remote filesystem proxy in the kernel.
2. A read-only filesystem in userspace.
3. ext4, with its journal, on a disposable secondary volume.
4. Block-service proxies and userspace storage drivers.
5. Recovery, durability and cache-consistency tests.
6. Partition and loop-device management.

The default QEMU shell root uses the service pager path above. E4 has a USB secondary block proxy; E5 tests journal interruption and device flush ordering.

### E6 partition and loop services

`usbstoraged` reads sector zero and parses the four primary MBR slots at probe and on `BLKRRPART`. Rebuild kernel and rootfs together: `USB_ANNOUNCE` now takes a `DaveosPartitionTable` under a new ioctl number, and `USB_SCAN` returns that same table. The kernel validates ranges and disk identity before replacing partition views. Open views retain their old offsets across a rescan and fail with `EIO` after driver death. Built-in and module disks still parse the MBR in the kernel.

`loopd` (class 11) serves ordinary RAM files, writable `ext4d` volumes and the permanent kernel ext4 recovery root. It gets one private `MOUNT_FD` per attachment, never a pathname. Each `DriverIo` transfers up to 64 KiB in 512-byte sectors. Reads zero-pad the last sector; writes cannot extend the image. Filesystem images must be nonempty and at most `UINT32_MAX` bytes. Attachment and raw opens for these images require `CAP_SYS_ADMIN` in the initial user namespace.

The kernel reserves four slots and pins the attachment during I/O and mounts. A grant excludes competing writers by mount and inode, including hard links and previously opened descriptors. Shared pages and active executable paging leases prevent attachment. The private descriptor keeps a detached secondary mount alive. `squashfsd` can read through `loopd` to `ext4d`; `ext4d` cannot mount a loop or a file on another service filesystem. This keeps the request chain acyclic.

After driver loss, unmount and detach the old image before attaching again. Old descriptors never switch to a replacement driver. If a live `loopd` reports a final `fsync` failure, detach returns the error but frees the slot. Without a supervisor binding, or for memfds and other filesystems (including secondary built-in ext4), the kernel loop implementation remains available.

### Where the work is

- `~/daveos`, branch `microkernel-experiment`, E1/E2 in `16af357`, E3 in `57a7372`, userspace TCP, QEMU display and E4 USB storage in `78bc765`.
- `~/c_compiler`, branch `master`, needs `043068d4` (capture deduction). Build with that compiler before building `squashfsd`.

### What was written

- `proto/service.proto`: `Fs*` messages (mount, lookup, stat, statfs, read, readdir, readlink, child name; E3 adds create, write, truncate, set mode and sync). Protocol v6 adds namespace, owner and time mutations and distinct atime, mtime and ctime in stat replies.
- `kernel/abi/service_protocol.h`: `DAVEOS_SERVICE_CLASS_FS` (5) and `DAVEOS_SERVICE_CLASS_EXT4` (6). Protocol v5 adds RAMFB (7) and USB_STORAGE (8).
- `kernel/dev/service_device.cc`: separate `fs` and `ext4` slots share `ServiceFsProxy`. Only `svcext4` opts into writable operations. Boot skips global constructors: RPC descriptors must be statically initialized.
- `kernel/subspace/service_endpoint.{h,cc}`: replies can be copied to a kernel buffer (`rx_kbuf`), `kMaxArg` is 320 instead of 128, and ops with no output struct skip the copy-out.
- `kernel/boot/builtin_mods.cc` registers `svcfs`. The mount root, open vnodes, bind mounts and namespace copies keep the proxy alive. Unmount detaches the path; the last reference releases the remote object. Failed publication drops the proxy too.
- For `svcfs` the kernel opens the source read-only in the caller's namespace. `DAVEOS_SERVICE_IOC_MOUNT_FD` takes a pending request ID and hands the driver a close-on-exec descriptor once. Regular images need no loop slot. Explicit block devices also work via seek/read; `File::pread` rejects device descriptors.
- Explicit loop sources stay pinned until the driver closes the granted file. `losetup -d` can return `EBUSY` after unmount while a detached file remains open or the driver is processing release. Automatic loops are reserved for their owning mount and its namespace copies.
- `user/services/squashfsd.cc`: SquashFS 4.0 reader (gzip and uncompressed). `drvd fs /sbin/squashfsd` runs it. There is no `svc_*` toggle or AdAstra config for it.
- The test image overrides `net_services` so AdAstra doesn't reserve the two network bindings that `tools/test_services.py` exercises manually.

### Reproduction

Create the mount point **on the ext4 root**. `/tmp` is tmpfs and its children have no filesystem ID for `sys_mount()` to cover. The source image can be on tmpfs.

```sh
mkdir -p /mnt /tmp/sqsrc
echo hello > /tmp/sqsrc/hello
/bin/mksquashfs /tmp/sqsrc /tmp/test.sqfs
/sbin/drvd fs /sbin/squashfsd &
driver=$!
sleep 0.2
/sbin/mount -t svcfs /tmp/test.sqfs /mnt
cat /mnt/hello
/sbin/umount /mnt
kill -TERM $driver
wait $driver
```

### Two unrelated regressions

1. `netd` UDP bind timed out because Phaser embeds metadata for reachable types. After adding `Fs*`, `SockOpen` alone took 1,008 bytes. Nested `SockBind.addr` exhausted the 1,024-byte buffer and the driver saw generation/request ID zero. Protocol v3 reserves 2,048 bytes and checks `AllocationFailed()` after filling both requests and replies. Symlink targets travel as payloads, not header strings.
2. DaveCC used to compile a lambda's `operator()` before its enclosing inline function deduced a captured range-for local. The compiler fix delays the definition until capture deduction. See `cxx_testsuite/tests/exec/1127_range_for_lambda_member_template.cpp` for the reproducer and runtime check.

### Limits and next work

- Keep SquashFS images immutable while mounted. The reader caches the most recent directory and data block. It limits files to 32-bit lengths, directories to 1 MiB of encoded entries, the inode count to 1,048,576 and link targets to 4,095 bytes.
- A crashed service leaves its old mounts dead. Unmount and mount again to use the new endpoint. Do not silently reconnect old handles. A removable service cannot host a nested mount: the target would be unreachable after a crash. The permanent service root can host tmpfs, ramfs, svcfs and svcext4 mounts with pinned cover inodes.

### E3 userspace ext4

`/sbin/drvd ext4 /sbin/ext4d &` serves `/sbin/mount -t svcext4 /tmp/volume.img /mnt`. Once `usbstoraged` announces a disposable USB disk, substitute `/dev/sda` for a whole-disk filesystem or `/dev/sda1` for the first DOS primary partition. Use a copy of a `tools/mkext4.py` image, not a host distro's ext4 image. The daemon shares `kernel/fs/ext4.cc` and `ext4_journal.cc` via `DAVEOS_EXT4_SERVICE`, with per-mount caches, a 4 KiB layout check, no formatter and a private seek/read/write/fsync descriptor. It handles one request at a time.

RAM grants fix the file size and block other writers, including previously opened fds. Root-backed files, kernel disks, loop backings and devices, memfds, secret files, shared pages and filesystem-service-backed images are excluded. A USB grant requires no existing raw opens anywhere on the disk and excludes new ones, rescans and other mounts across all its partitions. An open file on a detached mount keeps the grant busy; even after final close `Release` is asynchronous. Restarting storage invalidates the old generation, including cached reads. Unmount and mount afresh after either daemon dies.

Before servicing a block-backed request, `ext4d` selects its request ID on the private grant with `DAVEOS_SERVICE_IOC_VOLUME_REQUEST`. The kernel validates the disk generation and the pending request on that mount, and charges the caller's cgroup for the resulting block I/O, including journal writes. If the group disappears, its reused slot cannot inherit the charge.

The VFS serializes lookup through vnode publication and checks live inode references before removal. Supported operations include create with masked mode, mkdir, regular hard links, short and long symlinks, unlink, rmdir, same-volume rename with replacement, chmod, chown, timestamp updates, truncate and fsync. Until there is orphan tracking, removing or replacing the last link of a pinned inode, or moving a pinned directory across parents, returns `EBUSY`.

Writes use payload chunks up to 64 KiB. The userspace journal flushes six stages in order: stale-record invalidation, data and descriptor, dirty marker, commit, home blocks, clean marker. The driver syncs before acknowledging a mutation. Commit/flush errors persist until unmount; never retry a timed-out mutation automatically.

`python3 tools/test_ext4_recovery.py` uses the **kernel** ext4 driver with `kernel_loop` enabled. It builds two disposable 4 MiB images with a single JBD2 transaction interrupted before or after the commit record. QEMU sees the old or new marker respectively, replays once per image, and retains a newly created file on remount. This is a recovery baseline, not a power-loss or storage-flush test.

`python3 tools/test_ext4_recovery.py --service` runs the same fixtures over Subspace and pipe, plus a stale commit, a replay tag targeting the journal itself and a nearly full volume. It checks grant and inode lifetimes, links, renames, removal, owner, permissions and nanosecond timestamps across remount. It also covers multi-request I/O, truncate, fsync, driver death after acknowledgment and readback with the kernel driver. A loop on the failed volume must reject reads and report the failed flush on detach.

Keep every mutation inside `Ext4Fs::transact()`. An inner `JournalScope` alone commits even on early return. The outer transaction discards staged allocations on operation failure and refuses to spill mid-request. The full-volume test requires an unchanged image after a failed four-block write with only three blocks free, then checks a smaller retry. A large syscall can still complete earlier RPC chunks and return a short count.

### E5 journal interruption tests

Build `//user/services:ext4_barrier_test` along with the kernel and rootfs, then run `python3 tools/test_ext4_recovery.py --barriers` (introduced in `8f77221`). The test binary is installed only in a disposable QEMU image. It links the same EL0 ext4 and journal sources as `ext4d` against a simulated disk with separate volatile and durable copies.

QEMU passed a clean transaction and 18 injected failures: before and after persisting each of six transaction flushes and two replay flushes, plus partial home-block writes during checkpoint and replay. The test discards volatile data, remounts, checks file bytes, inode size and free blocks, then remounts again without further writes. The old version must survive until the commit record is durable; the new version must survive thereafter. A failed flush now makes `statfs` return `EIO` like other operations, rather than reporting unconfirmed allocations.

Another 13 `--barriers` cases interrupt cross-parent directory rename with replacement before and after each flush and midway through checkpoint. Both cold mounts must see consistent names, `..`, link counts, free inodes and free blocks.

`python3 tools/test_ext4_recovery.py --torn` passed 112 torn-write cases in QEMU: 14 byte ranges across six transaction and two replay flushes. Each pending 4 KiB write retains the same range, including cuts inside the JBD2 header and tags, all seven internal 512-byte boundaries, and a missing first sector. Previously, persisting only the first 12 bytes of the descriptor left a dirty journal with a valid header but no tags, preventing mount. EL0 now keeps the log clean until the entire descriptor and data are durable. Replay still rejects malformed committed records. Kernel journal ordering is unchanged.

`python3 tools/test_ext4_usb.py` runs the committed fixture on `/dev/sda` over Subspace and `/dev/sda1` over pipes. It checks a separate client's `io.stat`, restarts both daemons independently and verifies `EIO` on stale descriptors. It groups QEMU's SCSI WRITE(10) addresses by SYNCHRONIZE CACHE(10), checks replay and every transaction against the journal layout, then reads back the image on the host, including the clean journal marker and guard bytes outside the partition. This checks command ordering and selected interruption points, not physical power-loss durability.

To run a short guest script on its own, use `boot()` and `shell_image()` from `tools/test_exec_startup.py`, as `tools/test_adastra_restart.py` does. In guest scripts use full paths such as `/sbin/mount`, because `/sbin` is not in `PATH`.

## Phase E verification (before exclusive userspace TCP)

QEMU (HVF/GICv3, 2 CPUs):
- E3 passed `python3 tools/test_ext4_recovery.py` with and without `--service`, `tools/test_services.py`, `tools/test_adastra_sockets.py` and `tools/test_adastra_restart.py` in the checked-in configuration. Both kernels and `//:rootfs_img` also built with `kernel_services` and `kernel_loop` disabled together. Pi 4 was build-only.
- `python3 tools/test_services.py` passed. The filesystem test covers invalid-image retries and descriptor counts, compressed regular images over Subspace, uncompressed loop devices over pipes, multi-block checksums, long names and symlinks, read-only opens, detached files and bind mounts, and crash/remount. Device, hardware grant, pinmux, `netd` restart/fallback and NIC DHCP/ping tests passed. Each transport completed 1,100 restarts with unchanged `MemFree` and 40,000 fuzzed replies.
- `python3 tools/test_adastra_sockets.py` and `python3 tools/test_adastra_restart.py` both passed with `svc_netd` on and off, `svc_netnic` on.
- `//:kernel`, `//:kernel_rpi4` and `//:rootfs_img` built with `kernel_services` on and off. The checked-in configuration was restored.

DaveCC: `//cxx_testsuite:exec_aarch64` and `:exec_aarch64_O2` passed the new case (1,135 and 1,141 passes). The full suites still have 9 and 3 failures respectively, identical to `362e51cb`. With DaveOS C++26 flags the baseline rejects the reproducer; `043068d4` compiles it.

The lexical suite passed all 61 tests. The eight syntax failures also appeared on the baseline before it timed out. The new x86-64 case could not run: guest libc lacks `sched_getaffinity`, a link failure also present in existing tests.

## Pi 4 Hardware Validation (Next Step)

Phase E was cross-built only. `TODO.md` item 344 records earlier hardware results: `genetd` brought up eth0, but DHCP did not receive an OFFER.

### 1. Build the Pi 4 image with services enabled
In `daveos_config.bzl`, set `"kernel_services": True`, then build:
```sh
arch -arm64 /opt/homebrew/bin/bazel build //:rpi4_sd_img //user/services:all \
    //kernel/modules/gpio:gpio_ko //kernel/modules/i2c:i2c_ko //kernel/modules/spi:spi_ko
```
Restore the original settings after any configuration experiments.

### 2. What to test on Pi 4
1. **Hardware `gpiod` over MMIO grant:**
   - Ensure `gpio.ko` is not loaded (`rmmod gpio` if loaded).
   - Run `/sbin/drvd gpio /sbin/gpiod &`.
   - Expect stderr: `gpiod: bcm2711 gpiochip0 (reserved pins 0xc000)` (bits 14 and 15 = UART0).
   - Run `/bin/demo/gpio_demo` — should report `hw=1` and `lines=58`.
   - Verify UART0 pins (GPIO 14/15) return `EBUSY` when configured/written via `/dev/gpiochip0` so the serial console stays alive.
2. **Pinmux coordination with `i2c.ko` and `spi.ko`:**
   - With `gpiod` running, `insmod /lib/modules/i2c.ko` and `insmod /lib/modules/spi.ko`.
   - Run `/bin/demo/service_demo pinmuxgpiod claimed` — GPIO 2 must return `EBUSY`, GPIO 5 must succeed.
   - `rmmod spi` and `rmmod i2c`, then `/bin/demo/service_demo pinmuxgpiod clear` — GPIO 2 must succeed again.
3. **MMIO revocation & restart:**
   - Kill `gpiod` (`kill -9 $(pidof gpiod)`): `drvd` should restart it cleanly, and `/bin/demo/gpio_demo` should still work on a fresh open.
   - Stop `drvd` (`kill -TERM`): `/dev/gpiochip0` should disappear (`ENXIO`), and `insmod /lib/modules/gpio.ko` should succeed again.
4. **Userspace Ethernet (`genetd`), which needs no GPIO access:**
   - Either set `"kernel_services": True` and `"svc_netnic": True` in `daveos_config.bzl` (the `net_services` subsystem runs `/sbin/drvd netnic /sbin/genetd`, and the builtin GENET driver is skipped automatically), or leave `"svc_netnic": False`, boot with `daveos.netnic` in `bootargs`, and run `/sbin/drvd netnic /sbin/genetd &` by hand.
   - Expect `bcmgenet: skipped, userspace NIC driver selected`, then `genetd: eth0 <mac> up` and `genetd: eth0 link up 1000 Mbps full duplex` after a few seconds.
   - With services enabled, make sure `netd` is ready before DHCP, including on a built-in NIC. Set `"svc_netd": True` for AdAstra autostart or run `/sbin/drvd net /sbin/netd &` manually.
   - Run `dhcp eth0`, then ping the gateway. Verify the physical LAN separately from QEMU SLIRP.
   - `kill -9` `genetd`: `drvd` restarts it. Run `dhcp eth0` and ping again.
   - `service: NIC DMA did not stop` means the GENET stop timed out on teardown.

### 3. Likely Pi 4 things to watch for if something fails
- **Device-nGnRnE PTE attributes on BCM2711:** `arch/aarch64/pgtable.cc` encodes `leaf.device` with `AttrIndx = 0` (MAIR index 0), `kAf | kNg`, no `kIsh`, and `kPxn | kUxn`. Double-check `MAIR_EL1` index 0 on Pi 4 if EL0 MMIO reads/writes fault or hang.
- **GICv2 `disable_irq`:** Pi 4 uses GIC-400 (GICv2); `Gic::disable_irq_v2` writes `GICD_ICENABLER` (`0x180`). QEMU HVF tests GICv3, so GICv2 `disable_irq` has been compiled but not exercised on hardware yet.
- **BCM2711 GPIO register access width:** `gpiod.cc` uses 32-bit `volatile uint32_t` accesses to `GPFSEL`/`GPSET`/`GPCLR`/`GPLEV`/`PUP_PDN`, matching `kernel/modules/gpio/gpio.cc`.
- **`genetd` DHCP:** check the 16-entry ring (the builtin driver uses 256), the TX-done interrupt (bit 16) and cache maintenance on the 2 KiB buffers in each page-aligned DMA pool.

## After Hardware Validation
- Next network validation: test IPv6 router advertisements and changes to static addresses and gateways with a controlled peer. Pi 4 Ethernet and Wi-Fi still need physical testing.
