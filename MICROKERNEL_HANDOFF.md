# Microkernel Experiment Handoff (`microkernel-experiment`)

Branch: `microkernel-experiment` (branched off `main` at `f98bccd` "Add microkernel exploration TODO").
All microkernel work is opt-in via `"kernel_services": True` in `daveos_config.bzl` (default `False`) and `daveos.bootstrapd` on the kernel command line.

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
5. `d4de1a0` — **Phase C3: `bootstrapd` static PID 1 supervisor**
   - `/sbin/bootstrapd` (`user/bin/bootstrapd.cc`), statically linked (no `PT_INTERP`).
   - Opt-in via `daveos.bootstrapd` kernel bootarg; supervises `/sbin/init`, reaps adopted orphans, enforces restart limits (default 5 per 60 s), optional recovery console (`status`/`restart`/`stop`/`start`).
   - Verified by `tools/test_bootstrapd.py` in both hand-run and PID 1 modes.
6. `e568e19` — **Phase C4: Pinmux ownership coordination with I²C/SPI**
   - `kernel/dev/pinmux.{h,cc}` (always built) + kapi exports (`daveos_pinmux_claim/release/reserved`).
   - `i2c.ko` claims GPIO 2/3, `spi.ko` claims GPIO 7–11; Pi 4 board reserves UART0 GPIO 14/15.
   - `DAVEOS_SERVICE_IOC_PINMUX_CLAIM` for userspace drivers (released on `revoke()`).
   - `gpiod` re-checks `PINMUX_INFO` on every mutating request.
   - Mediated RW virtio-mmio slot grant added to `bench` class for Phase D shape testing.

## Verified on QEMU

All of the following pass on QEMU (HVF/GICv3, 2 CPUs):
- `python3 tools/test_services.py` (with `"kernel_services": True`): device parity, Subspace + pipe transports, payloads up to 64 KiB, `hw_grants` (MMIO map/revoke, mediated sub-page RW, IRQ attach/ack/revoke, DMA alloc/free, pinmux claim/revoke), `i2c.ko` + `spi.ko` pinmux coordination under live `gpiod`, 1,100 restarts with zero leak, 40,000 fuzzed replies per transport.
- `python3 tools/test_bootstrapd.py`: hand-run supervision + PID 1 mode (`daveos.bootstrapd`) supervising `/sbin/init` through `adastra ready` and reaping an orphan.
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
4. **Optional: `bootstrapd` as PID 1 on Pi 4:**
   - Boot with `daveos.bootstrapd` in `bootargs`; verify `proc 1 (bootstrapd)` starts `/sbin/init` and brings up AdAstra normally.

### 3. Likely Pi 4 things to watch for if something fails
- **Device-nGnRnE PTE attributes on BCM2711:** `arch/aarch64/pgtable.cc` encodes `leaf.device` with `AttrIndx = 0` (MAIR index 0), `kAf | kNg`, no `kIsh`, and `kPxn | kUxn`. Double-check `MAIR_EL1` index 0 on Pi 4 if EL0 MMIO reads/writes fault or hang.
- **GICv2 `disable_irq`:** Pi 4 uses GIC-400 (GICv2); `Gic::disable_irq_v2` writes `GICD_ICENABLER` (`0x180`). QEMU HVF tests GICv3, so GICv2 `disable_irq` has been compiled but not exercised on hardware yet.
- **BCM2711 GPIO register access width:** `gpiod.cc` uses 32-bit `volatile uint32_t` accesses to `GPFSEL`/`GPSET`/`GPCLR`/`GPLEV`/`PUP_PDN`, matching `kernel/modules/gpio/gpio.cc`.

## After Hardware Validation
Once Pi 4 GPIO + pinmux + `bootstrapd` are verified, move to **Phase D (Socket ABI and networking)** in the plan:
- Replace concrete TCP/UDP downcasts in `kernel/fs/fdtable.cc` with a common socket backend (`InetSocketProxy`).
- Stand up `netd` (with batched multi-packet rings, since Phase B bulk benchmarks showed 1-packet-per-request tops out at ~80 MB/s at 1,500 B).
- Have `bootstrapd` supervise `netd` independently of AdAstra.
