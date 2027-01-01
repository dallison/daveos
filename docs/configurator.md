# DaveOS Build Configurator

DaveOS uses a single human-editable Starlark file, `daveos_config.bzl`, at the
repository root to control which kernel subsystems, loadable kernel modules
(`.ko`), Adastra flight services, and `/bin` packages are built and installed
into `rootfs.img`.

Bazel reads `daveos_config.bzl` directly, so disabling components avoids both
building them and packaging them into the root filesystem.

## Kernel mode

Open **Kernel Subsystems → Kernel mode**, the first row in both configurators.
Press `Space` in the terminal or select a segment in the macOS app. Save and
rebuild the kernel and root filesystem together.

- **Microkernel** (`kernel_services = True`, checked in on this branch) runs
  supported drivers in userspace and the IP stack in `netd`. On QEMU, the
  normal service boot also uses `virtioblkd` and `ext4d` for the root disk.
  Keep **Autostart netd** enabled for automatic networking.
- **Monolithic** (`kernel_services = False`) uses the kernel IP stack and
  built-in or loadable drivers. Network service autostart settings are ignored.

### ext4 in the microkernel

**Kernel Subsystems → ext4 in the microkernel** (`kernel_ext4`, off by default)
trades isolation for a faster boot and a smaller kernel image. It has no effect
on a monolithic kernel, which always uses the kernel driver.

- **Off:** on QEMU, `virtioblkd` and `ext4d` run the root disk in userspace. The
  kernel embeds a static copy of both to start from (`ext4_boot`, 8.6 MB).
- **On:** the kernel's virtio-blk and ext4 drivers run the root disk. Neither
  process runs, and `ext4_boot`, `/sbin/ext4d` and the `svcext4` mount type are
  left out. Other drivers stay in userspace. A bug in either kernel driver can
  then corrupt or crash the kernel, including when it parses a damaged disk.

With it on, mount other ext4 volumes with `mount -t ext4`, including USB disks
served by `usbstoraged`. Only one can be mounted at a time besides the root. A
USB mount claims the whole disk; after a driver restart or unplug, unmount and
mount again. Unrecognised USB disks are refused, but the kernel driver still
**formats** other unrecognised volumes, such as image files. The `--ext4d-root`
boot option stops the boot. Check a build with `python3 tools/test_kernel_ext4.py`.

```sh
python3 tools/configurator/daveos_config.py --enable kernel_ext4   # or --disable
```

Switching profiles preserves both settings. Configurations without `kernel_services`
default to Monolithic. The `--kernel-root` boot option only changes root disk
handling; it does not change the kernel mode.

---

## Ways to Configure a Build

### 1. Curses TUI (macOS & Linux)

Run the zero-dependency Python 3 `curses` interface:

```sh
python3 tools/configurator/daveos_config.py
```

Key bindings:
- `Up` / `Down` (or `j` / `k`): Move selection
- `Left` / `Right` (or `Tab` / `Shift-Tab`): Switch category
- `Space` / `Enter`: Toggle the selected option (enabling an option automatically enables its dependencies)
- `p`: Cycle through built-in and custom profiles
- `P` (Shift-P): Save the current toggles as a named custom profile
- `D` (Shift-D): Delete the currently active custom profile
- `a` / `n`: Enable all / disable all options in the current category
- `s`: Save `daveos_config.bzl`
- `q`: Quit

### 2. Command-Line Interface (Scripts & CI)

```sh
# List built-in and custom profiles
python3 tools/configurator/daveos_config.py --list-profiles

# Show the currently active configuration
python3 tools/configurator/daveos_config.py --show

# Select one kernel mode without changing the feature profile
python3 tools/configurator/daveos_config.py --kernel-mode microkernel
python3 tools/configurator/daveos_config.py --kernel-mode monolithic

# Switch to a built-in or custom profile
python3 tools/configurator/daveos_config.py --profile rtos

# Start from a profile, customize it, and save as a reusable custom profile
python3 tools/configurator/daveos_config.py --profile rtos --enable pkg_vim svc_sshd \
  --save-profile pi-field --description "RTOS + Vim and SSH"

# Delete a custom profile
python3 tools/configurator/daveos_config.py --delete-profile pi-field
```

Custom profiles are stored as human-editable JSON files in
`tools/configurator/profiles/<name>.json` and are shared between the curses
TUI, the CLI, and the macOS GUI app.

### 3. Native macOS GUI App

Build and launch the SwiftUI app bundle:

```sh
./tools/configurator/macos/build_macos.sh
open tools/configurator/macos/DaveOSConfigurator.app
```

The app provides a category sidebar, one-click profile buttons, live option
search, automatic dependency resolution, and `Cmd+S` to write `daveos_config.bzl`.
You can also point it at a different config file with `DAVEOS_CONFIG=/path/to/daveos_config.bzl`.

### 4. Editing `daveos_config.bzl` by Hand

`daveos_config.bzl` is a plain dictionary of booleans:

```python
PROFILE = "custom"

CONFIG = {
    "kernel_tcp": True,
    "pkg_python": False,
    ...
}
```

After saving any change, run your normal Bazel build (`bazel build //:kernel //:rootfs_img`, `make run`, etc.).

---

## Build Profiles

| Profile | Enabled | Intended Use |
| --- | --- | --- |
| `all` | 49 / 49 | **Full DaveOS image (default).** Every kernel subsystem, loadable module, Adastra service, language runtime (DaveCC, Python, Java, Aikido, Wasm), editor, emulator, X11, Wayland, and demo/smoke binary. Use this for full regression testing and showcasing everything in the repo. |
| `development` | 44 / 49 | **Self-hosted development workstation.** Includes DaveCC toolchain/debugger, Vim, Python, Java, SSH, DaveWM graphics/terminal, X11, Wayland, full networking, compression, and POSIX tools. Drops BBC Micro emulator, smoke/demo binaries, `demo.ko`, `telnetd`, and `ftpd`. |
| `server` | 23 / 49 | **Headless network server.** Includes TCP/UDP/IPv6, `AF_PACKET`, SquashFS, loop devices, System V IPC, `virtio_net.ko`, Adastra, `syslogd`, DHCP, NTP, Dropbear SSH, Vim/`ed`, `curl`/`wget`, network utilities, compression, POSIX text/system tools, and `/bin/perf`. Drops GUI (`davewm`/HDMI/X11/Wayland), audio, Wi-Fi, USB xHCI, compilers/languages, and demos. |
| `minimal` | 10 / 49 | **Small networked POSIX system.** Includes TCP/UDP, System V IPC, `virtio_net.ko`, Adastra, `syslogd`, DHCP, core shell, basic network utilities, system utilities, and `/bin/perf`. Good for fast iteration on kernel/network features. |
| `rtos` | 3 / 49 | **Minimal embedded RTOS.** Lean kernel with networking, Wi-Fi, USB, sound, SquashFS, DaveFS, and loop devices compiled out, plus only `gpio.ko`, `i2c.ko`, and `spi.ko` (with their userspace libraries) and the core shell/filesystem commands (~68 binaries vs. 315 in `all`). Adastra is excluded; `/sbin/init` automatically falls back to spawning `/sbin/getty` directly on the console. |

If you modify individual options so they no longer match a preset, `PROFILE` is recorded as `"custom"`.

---

## Option Categories

1. **Kernel Subsystems (`kernel_*`)** — Built-in kernel features (`tcp`, `udp`, `ipv6`, `packet`, `wifi`, `usb_xhci`, `sound`, `squashfs`, `davefs`, `loop`). When disabled, their `.cc` sources are omitted from `kernel/BUILD.bazel`, `-DDAVEOS_CONFIG_<NAME>=0` is passed, and `kernel/kern/config_stubs.cc` provides `KError::Notsup` / no-op stubs.
2. **Kernel Modules (`kmod_*`)** — Loadable `.ko` modules installed in `/lib/modules` (`virtio_net`, `hdmi`, `usb_storage`, `gpio`, `i2c`, `spi`, `demo`) and their userspace bus libraries (`libgpio.so`, `libi2c.so`, `libspi.so`).
3. **Services (`svc_*`)** — Adastra launcher and `/etc/flight` service configs (`adastra`, `syslogd`, `network`/DHCP, `ntp`, `sshd`, `telnetd`, `ftpd`, `davewm`, and `xserver` when X11 is enabled), plus the optional X11 stack (`xserver`, X11 client libraries, `x11demo`, `xlibdemo`, `ico`) and Wayland stack (`waycomp`, prebuilt `libwayland`, `waydemo`).
4. **Dev Tools & Languages (`pkg_devtools`, `pkg_python`, `pkg_java`, `pkg_aikido`, `pkg_wasm`)** — Self-hosted DaveCC/daveld/davedb/make/nm/size/ldd/strace, CPython 3.13, OpenJDK 21 (when `build/openjdk.tar` is staged), Aikido, and `wasm-render`.
5. **Editors & Apps (`pkg_vim`, `pkg_ed`, `pkg_curio_apps`, `pkg_bbc`, `pkg_doom`)** — Vim 9.2, `ed`, Curio TUI tools (`actmon`, `tput`, `clear`, `reset`), the BBC Micro emulator, and Doom (`/bin/doom` with Freedoom).
6. **Networking (`pkg_curl`, `pkg_wget`, `pkg_net_tools`)** — HTTP clients and diagnostic utilities (`ping`, `ifconfig`, `route`, `netstat`, `nc`, `tcpdump`, `wifi`, etc.).
7. **Compression (`pkg_compression`)** — `tar`, `pax`, `gzip`, `zip`/`unzip`, `zstd`, `xz`, `bzip2`, `lz4`, `brotli`, and their shared codec libraries.
8. **Utilities & Demos (`pkg_text_utils`, `pkg_sys_utils`, `pkg_perf`, `pkg_demos`)** — POSIX text filters, system/disk tools, `/bin/perf` (`stat`, `record`, `report`), and `/bin/demo` smoke binaries.

Core shell, process-inspection, and filesystem utilities (`sh`, `init`, `getty`, `login`, `ps`, `top`, `memacct`, `kstat`, `ls`, `cat`, `cp`, `mv`, `rm`, `mkdir`, `mount`, `umount`, `halt`, `insmod`, `rmmod`, `lsmod`, etc.) are always installed so every profile boots to a usable system.

### Automatic Dependencies

Enabling an option in the TUI, CLI, or macOS app automatically enables what it requires:
- `kmod_usb_storage` → `kernel_usb_xhci`
- `svc_network`, `svc_ntp` → `kernel_udp`
- `svc_sshd`, `svc_telnetd`, `svc_ftpd`, `pkg_curl`, `pkg_wget` → `kernel_tcp`
- `svc_davewm` → `kmod_hdmi`
- `pkg_doom` → `svc_davewm`
- `svc_x11` → `svc_davewm`
- `svc_wayland` → `svc_davewm`
- `svc_dbus` → `kmod_dbus`, `pkg_chromium` (provides the libdbus runtime)
- `pkg_chromium` → `svc_x11`, `pkg_compression`, `kernel_bpf`

**Microkernel mode** adds `DAVEOS_SYS_SERVICE_BIND`
(`kernel/abi/service_protocol.h`) and the `/sbin/drvd` supervisor. Flight
starts the selected driver services. To try the optional GPIO driver manually,
run `drvd gpio /sbin/gpiod` with `gpio.ko` unloaded. `tools/test_services.py`
compares the backends in QEMU, and with `--bulk` measures payloads of 64 B to
64 KiB.

Requests and replies are Phaser messages (`proto/service.proto`) on one of two
transports. Each class has a default in `kernel/dev/service_device.cc`, and
`drvd --transport=subspace` or `--transport=pipe` overrides it for one driver.
Most drivers work on both transports. `netd` and the userspace NIC drivers
require Subspace for their frame channels.

- `subspace` (the default): two private channels shared with the driver, which
  reads requests and builds replies in the slots. Data is copied once, between
  the caller and the slot. The kernel's end
  (`kernel/subspace/private_channel.h`) trusts nothing it reads from them.
- `pipe`: the driver reads requests from, and writes replies to, its endpoint
  descriptor. Data is copied twice, but no memory is shared. At most 1 MiB of
  requests can be queued; callers beyond that get `EAGAIN`.

Drivers get hardware through board-authorized grants on their endpoint
(`kernel/dev/hw_grant.h`): full-page MMIO mapped as Device-nGnRnE and
revoked on shutdown, mediated read/write for sub-page register blocks,
IRQs delivered on an eventfd with mask-on-interrupt and explicit rearm,
and kernel-owned DMA buffers that are quarantined when released without
confirmed quiescence. On Pi 4, `gpiod` drives the real GPIO controller
this way and refuses pins the kernel has reserved (UART0); elsewhere it
keeps the soft model.

GPIO pin ownership is coordinated through one kernel registry
(`kernel/dev/pinmux.h`, always built): `i2c.ko` claims GPIO 2/3 and
`spi.ko` claims GPIO 7-11 at load, userspace drivers can claim pins with
`DAVEOS_SERVICE_IOC_PINMUX_CLAIM` (released when the endpoint dies), and
`gpiod` re-reads the reserved mask on every mutating request, so pins
claimed after it started are refused with `EBUSY`.

**AdAstra supervision** (`/sbin/init`, `user/bin/init.cc`) is pid 1: it
reaps adopted orphans and restarts AdAstra with backoff if it dies. AdAstra
leads its own session, and init first stops every process left in it, so the
new services do not compete with old ones for ports, service endpoints or
the console. SSH sessions have their own session and are left alone; `getty`
hangs up its login when it is stopped.

The `net_services` subsystem (`//etc/flight:net_services`, or
`net_services_rpi4`) runs the userspace NIC driver and `netd` under `drvd`
when `svc_netnic`/`svc_netd` are on. `network` and `sshd` depend on it, and
`telnetd`/`ftpd` do through `network`. It is online once the drivers report
that they are serving (`notify_ready()` in `user/services/service_admin.h`).
With both options off it runs no processes, and on QEMU waits for the
`virtio_net.ko` subsystem.

With `kernel_services` enabled, `netd` owns the IP stack even if both TCP
and UDP are disabled. `svc_netd` controls autostart only. If it is off,
start `/sbin/drvd net /sbin/netd` manually before DHCP or other clients.
There is no kernel IP fallback. `svc_netnic` selects a userspace NIC with
direct Subspace channels to `netd`; builtin and module NICs use a raw
Ethernet bridge. Disable `kernel_services` to build the kernel stack.

**BPF / seccomp** (`kernel_bpf`) is on in `all` and `development` and off
in `server`, `minimal` and `rtos`. You can enable it without Chromium.
To turn it off from a desktop profile, disable `svc_dbus`, `pkg_chromium`
and `kernel_bpf` together. Both QEMU and Pi 4 builds set `DAVEOS_CONFIG_BPF=1`
whenever Chromium is selected, even in a hand-edited configuration.
This build switch alone does not establish that Chromium is sandboxed.
