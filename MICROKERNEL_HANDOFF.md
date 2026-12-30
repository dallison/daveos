# Microkernel Experiment Handoff (`microkernel-experiment`)

Branch: `microkernel-experiment` (branched off `main` at `f98bccd` "Add microkernel exploration TODO").
All microkernel work is opt-in via `"kernel_services": True` in `daveos_config.bzl` (default `False`).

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
   - Remaining gap: a signal that arrives during the short request itself can drop data that `netd` has already dequeued.

## Verified on QEMU

All of the following pass on QEMU (HVF/GICv3, 2 CPUs):
- `python3 tools/test_services.py` (with `"kernel_services": True`): device parity, Subspace + pipe transports, payloads up to 64 KiB, `hw_grants` (MMIO map/revoke, mediated sub-page RW, IRQ attach/ack/revoke, DMA alloc/free, pinmux claim/revoke), `i2c.ko` + `spi.ko` pinmux coordination under live `gpiod`, 1,100 restarts with zero leak, 40,000 fuzzed replies per transport; `netd` sockets with restart and fallback; `virtionetd` DHCP + ping on first start, after `kill -9`, and after handing the device back to `virtio_net.ko`.
- `python3 tools/test_adastra_sockets.py` (with `svc_netd` on and off) and `python3 tools/test_adastra_restart.py`: Unix-socket control with `netd` running and stopped, and init restarting a killed AdAstra with fresh network drivers.
- Default builds (`"kernel_services": False`): `//:kernel`, `//:kernel_rpi4`, `//:rootfs_img`.

## Pi 4 Hardware Validation (Next Step)

`//:kernel_rpi4` builds cleanly, but **nothing on this branch has been run on a real Raspberry Pi 4 yet**.

### 1. Build the Pi 4 image with services enabled
In `daveos_config.bzl`, set `"kernel_services": True`, then build:
```sh
arch -arm64 /opt/homebrew/bin/bazel build //:rpi4_sd_img //user/services:all \
    //kernel/modules/gpio:gpio_ko //kernel/modules/i2c:i2c_ko //kernel/modules/spi:spi_ko
```
(Remember to set `"kernel_services": False` back before committing unless intentionally changing defaults.)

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
   - Run `dhcp eth0`, then ping the gateway.
   - `kill -9` `genetd`: `drvd` restarts it. Run `dhcp eth0` and ping again.
   - `service: NIC DMA did not stop` means the GENET stop timed out on teardown.
   - `"svc_netd": True` also launches `/sbin/drvd net /sbin/netd` under AdAstra on boot (note: `netd` is currently loopback-only and does not implement `SO_BINDTODEVICE`, so `dhcp` will not get a wire lease while `netd` is running).

### 3. Likely Pi 4 things to watch for if something fails
- **Device-nGnRnE PTE attributes on BCM2711:** `arch/aarch64/pgtable.cc` encodes `leaf.device` with `AttrIndx = 0` (MAIR index 0), `kAf | kNg`, no `kIsh`, and `kPxn | kUxn`. Double-check `MAIR_EL1` index 0 on Pi 4 if EL0 MMIO reads/writes fault or hang.
- **GICv2 `disable_irq`:** Pi 4 uses GIC-400 (GICv2); `Gic::disable_irq_v2` writes `GICD_ICENABLER` (`0x180`). QEMU HVF tests GICv3, so GICv2 `disable_irq` has been compiled but not exercised on hardware yet.
- **BCM2711 GPIO register access width:** `gpiod.cc` uses 32-bit `volatile uint32_t` accesses to `GPFSEL`/`GPSET`/`GPCLR`/`GPLEV`/`PUP_PDN`, matching `kernel/modules/gpio/gpio.cc`.
- **`genetd` has only been compiled.** Differences from the builtin driver to suspect first: a 16-entry ring instead of 256, RX buffers 32 bytes into a cache line instead of page-aligned, and the TX-done interrupt (bit 16) unmasked.

## After Hardware Validation
- Nothing queued here; next steps depend on Pi 4 validation.
