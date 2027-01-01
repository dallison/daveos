"""Shared schema, profiles, and daveos_config.bzl I/O for DaveOS configurators."""

from __future__ import annotations

import ast
import json
import re
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, List, Sequence, Tuple


@dataclass(frozen=True)
class ConfigOption:
    key: str
    category: str
    label: str
    description: str
    deps: Tuple[str, ...] = ()


CATEGORIES: Tuple[str, ...] = (
    "Kernel Subsystems",
    "Safety",
    "Kernel Modules (.ko)",
    "Services (Adastra)",
    "Dev Tools & Languages",
    "Editors & Apps",
    "Networking",
    "Compression",
    "Utilities & Demos",
)

OPTIONS: Tuple[ConfigOption, ...] = (
    # Kernel Subsystems
    ConfigOption("kernel_tcp", "Kernel Subsystems", "TCP Support",
                 "TCP runs only in netd with kernel_services, otherwise in the kernel. "
                 "Required by SSH, HTTP, FTP, Telnet."),
    ConfigOption("kernel_udp", "Kernel Subsystems", "UDP Support",
                 "UDP runs only in netd with kernel_services, otherwise in the kernel. "
                 "Required by DHCP, DNS, NTP."),
    ConfigOption("kernel_ipv6", "Kernel Subsystems", "IPv6 Stack",
                 "Built-in IPv6 neighbor discovery, ICMPv6, and dual-stack sockets (kernel/net/ipv6.cc)."),
    ConfigOption("kernel_packet", "Kernel Subsystems", "AF_PACKET Raw Sockets",
                 "Raw Ethernet frame capture sockets (kernel/net/packet.cc). Used by tcpdump."),
    ConfigOption("kernel_wifi", "Kernel Subsystems", "Wi-Fi (CYW43455 + WPA2)",
                 "Broadcom CYW43455 SDIO Wi-Fi driver, WPA2-PSK crypto, and Pi firmware blobs."),
    ConfigOption("kernel_usb_xhci", "Kernel Subsystems", "USB xHCI Host",
                 "PCI xHCI and HID. Microkernels run the USB stack, including storage, "
                 "in userspace. Safety requires isolated PCI DMA."),
    ConfigOption("kernel_sound", "Kernel Subsystems", "VirtIO Sound",
                 "VirtIO audio output driver (kernel/dev/virtio_snd.cc)."),
    ConfigOption("kernel_squashfs", "Kernel Subsystems", "SquashFS Filesystem",
                 "Read-only compressed SquashFS 4.0 filesystem driver (kernel/fs/squashfs.cc)."),
    ConfigOption("kernel_davefs", "Kernel Subsystems", "DaveFS Filesystem",
                 "Legacy DaveFS filesystem registration (ext4 remains the primary rootfs)."),
    ConfigOption("kernel_loop", "Kernel Subsystems", "Loop Block Devices",
                 "/dev/loop0..3 file-backed block devices (kernel/dev/loop.cc)."),
    ConfigOption("kernel_sysvipc", "Kernel Subsystems", "System V IPC",
                 "SysV shared memory, message queues, and semaphores (kernel/proc/sysvipc.cc)."),
    ConfigOption("kernel_bpf", "Kernel Subsystems", "BPF / seccomp",
                 "Kernel eBPF engine and classic BPF translation for seccomp. Required by Chromium."),
    ConfigOption("kernel_services", "Kernel Subsystems", "Kernel mode",
                 "Microkernel: userspace drivers and IP stack (netd). "
                 "Monolithic: kernel drivers and IP stack."),
    ConfigOption("kernel_ext4", "Kernel Subsystems", "ext4 in the microkernel",
                 "On: faster boot and a smaller kernel image, using the kernel ext4 and root disk "
                 "drivers. Off: isolate them in userspace (ext4d, virtioblkd) on QEMU. "
                 "Monolithic kernels always use kernel ext4."),

    # Safety overlay
    ConfigOption("kernel_safety", "Safety", "Kernel safety overlay",
                 "W^X, guarded stacks, alignment/SError, watchdog, hidden user frames, "
                 "budgets, syscall allowlist, SMMU on QEMU, and the EL2 monitor. "
                 "Combinable with all/rtos/server/minimal/development. Selected kmod_* "
                 "drivers are built in. Chromium, wasm, demo.ko, and Pi Wi-Fi are refused."),

    # Kernel Modules (.ko)
    ConfigOption("kmod_virtio_net", "Kernel Modules (.ko)", "virtio_net.ko",
                 "QEMU VirtIO Ethernet NIC loadable kernel module."),
    ConfigOption("kmod_hdmi", "Kernel Modules (.ko)", "hdmi.ko",
                 "HDMI / ramfb framebuffer loadable kernel module."),
    ConfigOption("kmod_usb_storage", "Kernel Modules (.ko)", "usb_storage.ko",
                 "Monolithic USB mass storage (built in with safety). Microkernels use "
                 "usbstoraged with xHCI regardless of this option.", deps=("kernel_usb_xhci",)),
    ConfigOption("kmod_dbus", "Kernel Modules (.ko)", "dbus.ko",
                 "D-Bus name ownership, subscriptions and routing module."),
    ConfigOption("kmod_gpio", "Kernel Modules (.ko)", "gpio.ko + libgpio.so",
                 "GPIO character device kernel module and userspace library/header."),
    ConfigOption("kmod_i2c", "Kernel Modules (.ko)", "i2c.ko + libi2c.so",
                 "I2C bus kernel module and userspace library/header."),
    ConfigOption("kmod_spi", "Kernel Modules (.ko)", "spi.ko + libspi.so",
                 "SPI bus kernel module and userspace library/header."),
    ConfigOption("kmod_demo", "Kernel Modules (.ko)", "demo.ko",
                 "Example loadable kernel module for insmod/rmmod testing."),

    # Services (Adastra)
    ConfigOption("svc_adastra", "Services (Adastra)", "Adastra Launcher",
                 "FlightDirector / StageZero service supervisor and /etc/flight configs."),
    ConfigOption("svc_syslogd", "Services (Adastra)", "syslogd",
                 "System logging daemon (/sbin/syslogd) and flight config."),
    ConfigOption("svc_network", "Services (Adastra)", "Network / DHCP",
                 "DHCP client (/sbin/dhcp) and automatic network bring-up.", deps=("kernel_udp",)),
    ConfigOption("svc_ntp", "Services (Adastra)", "NTP Time Sync",
                 "SNTP client (/sbin/ntpdate) for wall-clock synchronization.", deps=("kernel_udp",)),
    ConfigOption("svc_sshd", "Services (Adastra)", "SSH Server (Dropbear)",
                 "Dropbear SSH daemon (/sbin/sshd, dropbearkey) and flight config.", deps=("kernel_tcp",)),
    ConfigOption("svc_telnetd", "Services (Adastra)", "Telnet Server",
                 "Telnet daemon (/sbin/telnetd) for QEMU development.", deps=("kernel_tcp",)),
    ConfigOption("svc_ftpd", "Services (Adastra)", "FTP Server",
                 "FTP daemon (/sbin/ftpd) for QEMU development.", deps=("kernel_tcp",)),
    ConfigOption("svc_davewm", "Services (Adastra)", "DaveWM Graphics & Terminal",
                 "DaveWM window manager, dave-terminal, fbterm, gfxdemo, and HDMI flight configs.",
                 deps=("kmod_hdmi",)),
    ConfigOption("svc_x11", "Services (Adastra)", "X11 Server & Clients",
                 "Rootless X11 server (/bin/xserver) autostarted by AdAstra, hosted by DaveWM, libX11/libxcb runtime, x11demo, xlibdemo, and Debian ico.",
                 deps=("svc_davewm",)),
    ConfigOption("svc_dbus", "Services (Adastra)", "D-Bus system and session buses",
                 "Davebusd uses the libdbus wire codec packaged with Chromium.",
                 deps=("kmod_dbus", "pkg_chromium")),
    ConfigOption("svc_wayland", "Services (Adastra)", "Wayland Compositor & Clients",
                 "Wayland compositor (/bin/waycomp) hosted by DaveWM, prebuilt libwayland, and /bin/waydemo.",
                 deps=("svc_davewm",)),
    ConfigOption("svc_netd", "Services (Adastra)", "Autostart netd",
                 "Start the network stack when kernel_services is enabled. "
                 "If unchecked, start netd manually before network clients including DHCP."),
    ConfigOption("svc_netnic", "Services (Adastra)", "Autostart userspace NIC",
                 "Start virtionetd or genetd when kernel_services is enabled."),

    # Dev Tools & Languages
    ConfigOption("pkg_devtools", "Dev Tools & Languages", "DaveCC Toolchain & Debugger",
                 "Self-hosted davecc/daveld/archivist, target libcs, /usr/include, davedb, make, nm, size, ldd, strace."),
    ConfigOption("pkg_python", "Dev Tools & Languages", "Python 3.13",
                 "CPython 3.13 interpreter, standard library, and libffi."),
    ConfigOption("pkg_java", "Dev Tools & Languages", "OpenJDK 21 (Java)",
                 "OpenJDK 21 Zero runtime & javac (when build/openjdk.tar is staged)."),
    ConfigOption("pkg_aikido", "Dev Tools & Languages", "Aikido",
                 "Aikido scripting language runtime."),
    ConfigOption("pkg_wasm", "Dev Tools & Languages", "WebAssembly Renderer",
                 "wasm-render runtime and gfxdemo.wasm sample."),

    # Editors & Apps
    ConfigOption("pkg_vim", "Editors & Apps", "Vim 9.2",
                 "Vim text editor, runtime files, and /usr/share/vim/vimrc."),
    ConfigOption("pkg_ed", "Editors & Apps", "ed Line Editor",
                 "Classic POSIX line editor (/bin/ed)."),
    ConfigOption("pkg_curio_apps", "Editors & Apps", "Curio TUI Tools",
                 "Activity monitor (actmon), tput, clear, and reset."),
    ConfigOption("pkg_bbc", "Editors & Apps", "BBC Micro Emulator",
                 "BBC Micro / Master emulator (bbc, cumana) and ROM/disc images."),
    ConfigOption("pkg_doom", "Editors & Apps", "Doom",
                 "doomgeneric (/bin/doom) with Freedoom IWADs in a davewm window.",
                 deps=("svc_davewm",)),
    ConfigOption("pkg_chromium", "Editors & Apps", "Chromium Browser",
                 "Debian prebuilt Chromium, recursive shared libraries, fonts, and X11 Ozone flags. Run user/linux-dyn/fetch_chromium.sh first.",
                 deps=("svc_x11", "pkg_compression", "kernel_bpf")),

    # Networking
    ConfigOption("pkg_curl", "Networking", "curl",
                 "curl HTTP/HTTPS transfer utility.", deps=("kernel_tcp",)),
    ConfigOption("pkg_wget", "Networking", "wget",
                 "wget HTTP/HTTPS downloader.", deps=("kernel_tcp",)),
    ConfigOption("pkg_net_tools", "Networking", "Network Utilities",
                 "ping, ifconfig, route, netstat, nc, tcpdump, wifi, udptest, tcptest."),

    # Compression
    ConfigOption("pkg_compression", "Compression", "Compression & Archives",
                 "tar, pax, gzip/gunzip/zcat, zip/unzip, zstd, xz, bzip2, lz4, brotli and shared codec libs."),

    # Utilities & Demos
    ConfigOption("pkg_text_utils", "Utilities & Demos", "POSIX Text Utilities",
                 "grep, sed, awk, diff, head, tail, wc, sort, uniq, tr, cut, tee, xargs, bc, hexdump, md5sum, shasum, etc."),
    ConfigOption("pkg_sys_utils", "Utilities & Demos", "System Utilities",
                 "dmesg, free, uptime, df, du, find, dd, fdisk, blkid, mksquashfs, losetup, lspci, dpkg, subspacedump, etc."),
    ConfigOption("pkg_perf", "Utilities & Demos", "perf Profiler",
                 "/bin/perf stat, record, and report using /proc/perf samples and /proc/kstat counters."),
    ConfigOption("pkg_demos", "Utilities & Demos", "Smoke & Demo Binaries",
                 "Test/demo ELFs under /bin/demo, USER_ASM, vt_check, fido_check, subspace demos, and test DSOs."),
)

# Design choices rather than features: "enable/disable all" leaves them alone.
CHOICE_KEYS: Tuple[str, ...] = ("kernel_services", "kernel_ext4")

OPTION_BY_KEY: Dict[str, ConfigOption] = {opt.key: opt for opt in OPTIONS}

# Overlay keys are not part of a feature profile. Applying rtos/all/etc.
# leaves them unchanged so they can combine with any profile. They default off.
OVERLAY_KEYS: Tuple[str, ...] = ("kernel_safety", "kernel_services", "kernel_ext4")

# Network profiles select autostart without turning on the services overlay.
# Older configs that omit the selectors must not start new services on save.
DEFAULT_OFF_KEYS = OVERLAY_KEYS + ("svc_netd", "svc_netnic")

# Options the safety overlay cannot host. kmod_* stay selectable: the
# build links those drivers into the kernel instead of shipping .ko files.
SAFETY_INCOMPATIBLE: Tuple[str, ...] = (
    "kmod_demo",
    "pkg_chromium",
    "pkg_wasm",
    "kernel_wifi",
)


def _all_true() -> Dict[str, bool]:
    return {opt.key: (opt.key not in OVERLAY_KEYS) for opt in OPTIONS}


def _only(enabled: Sequence[str]) -> Dict[str, bool]:
    enabled_set = set(enabled)
    return {opt.key: (opt.key in enabled_set) for opt in OPTIONS}


def apply_profile_values(preset: Dict[str, bool], current: Dict[str, bool]) -> Dict[str, bool]:
    """Copy a feature preset and keep overlay keys from |current|."""
    values = dict(preset)
    for key in OVERLAY_KEYS:
        values[key] = bool(current.get(key, False))
    return values


PROFILES: Dict[str, Tuple[str, Dict[str, bool]]] = {
    "all": (
        "Everything enabled (default full DaveOS image).",
        _all_true(),
    ),
    "development": (
        "Full development OS: DaveCC, Vim, Python, SSH, DaveWM, networking, POSIX tools (no BBC/demos).",
        {
            **_all_true(),
            "pkg_bbc": False,
            "pkg_demos": False,
            "kmod_demo": False,
            "svc_telnetd": False,
            "svc_ftpd": False,
        },
    ),
    "server": (
        "Headless network server: TCP/UDP/IPv6, SSH, NTP, curl/wget, compression, POSIX tools (no GUI/audio/demos).",
        _only([
            "kernel_tcp", "kernel_udp", "kernel_ipv6", "kernel_packet",
            "kernel_squashfs", "kernel_loop", "kernel_sysvipc",
            "kmod_virtio_net",
            "svc_adastra", "svc_syslogd", "svc_network", "svc_ntp", "svc_sshd",
            "svc_netd", "svc_netnic",
            "pkg_vim", "pkg_ed", "pkg_curio_apps",
            "pkg_curl", "pkg_wget", "pkg_net_tools",
            "pkg_compression", "pkg_text_utils", "pkg_sys_utils", "pkg_perf",
        ]),
    ),
    "minimal": (
        "Small POSIX system: TCP/UDP, DHCP, syslogd, core shell & basic network tools.",
        _only([
            "kernel_tcp", "kernel_udp", "kernel_sysvipc",
            "kmod_virtio_net",
            "svc_adastra", "svc_syslogd", "svc_network", "svc_netd", "svc_netnic",
            "pkg_net_tools", "pkg_sys_utils", "pkg_perf",
        ]),
    ),
    "rtos": (
        "Minimal embedded RTOS: lean kernel + core shell & filesystem tools only (no networking/GUI/languages/demos).",
        _only([
            "kmod_gpio", "kmod_i2c", "kmod_spi",
        ]),
    ),
}


def resolve_dependencies(config: Dict[str, bool]) -> List[str]:
    """Enable any required dependencies for enabled options; returns newly enabled keys."""
    added: List[str] = []
    changed = True
    while changed:
        changed = False
        for opt in OPTIONS:
            if config.get(opt.key, False):
                for dep in opt.deps:
                    if not config.get(dep, False):
                        config[dep] = True
                        added.append(dep)
                        changed = True
    return added


def resolve_safety(config: Dict[str, bool]) -> List[str]:
    """Drop options the safety overlay cannot host. Returns disabled keys."""
    disabled: List[str] = []
    if not config.get("kernel_safety", False):
        return disabled
    for key in SAFETY_INCOMPATIBLE:
        if config.get(key, False):
            config[key] = False
            disabled.append(key)
    return disabled


def default_config_path() -> Path:
    return Path(__file__).resolve().parents[2] / "daveos_config.bzl"


def profiles_dir() -> Path:
    return Path(__file__).resolve().parent / "profiles"


def is_valid_profile_name(name: str) -> bool:
    return bool(re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]{0,47}", name)) and name not in PROFILES and name != "custom"


def load_custom_profiles() -> Dict[str, Tuple[str, Dict[str, bool]]]:
    pdir = profiles_dir()
    result: Dict[str, Tuple[str, Dict[str, bool]]] = {}
    if not pdir.is_dir():
        return result
    for p in sorted(pdir.glob("*.json")):
        name = p.stem
        if name in PROFILES or name == "custom":
            continue
        try:
            raw = json.loads(p.read_text(encoding="utf-8"))
        except Exception:
            continue
        desc = str(raw.get("description") or "Custom profile.")
        cfg_raw = raw.get("config")
        if not isinstance(cfg_raw, dict):
            continue
        values = {opt.key: bool(cfg_raw.get(opt.key, opt.key not in DEFAULT_OFF_KEYS))
                  for opt in OPTIONS}
        resolve_dependencies(values)
        result[name] = (desc, values)
    return result


def all_profiles() -> Dict[str, Tuple[str, Dict[str, bool]]]:
    merged: Dict[str, Tuple[str, Dict[str, bool]]] = dict(PROFILES)
    merged.update(load_custom_profiles())
    return merged


def save_custom_profile(name: str, values: Dict[str, bool], description: str = "") -> Path:
    if not is_valid_profile_name(name):
        raise ValueError(
            f"Invalid profile name '{name}' (use letters/digits/._-, cannot overwrite built-in profiles)"
        )
    pdir = profiles_dir()
    pdir.mkdir(parents=True, exist_ok=True)
    out = pdir / f"{name}.json"
    payload = {
        "description": description.strip() or f"Custom profile '{name}'.",
        "config": {opt.key: bool(values.get(opt.key, False)) for opt in OPTIONS},
    }
    out.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    return out


def delete_custom_profile(name: str) -> bool:
    if name in PROFILES:
        raise ValueError(f"Cannot delete built-in profile '{name}'")
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]{0,47}", name):
        return False
    target = profiles_dir() / f"{name}.json"
    if target.exists():
        target.unlink()
        return True
    return False


def load_config(path: Path | None = None) -> Tuple[str, Dict[str, bool]]:
    cfg_path = path or default_config_path()
    values = _all_true()
    profile = "all"
    if not cfg_path.exists():
        return profile, values

    for key in DEFAULT_OFF_KEYS:
        values[key] = False
    text = cfg_path.read_text(encoding="utf-8")
    tree = ast.parse(text, filename=str(cfg_path))
    for node in tree.body:
        if isinstance(node, ast.Assign) and len(node.targets) == 1 and isinstance(node.targets[0], ast.Name):
            name = node.targets[0].id
            if name == "PROFILE":
                val = ast.literal_eval(node.value)
                if isinstance(val, str):
                    profile = val
            elif name == "CONFIG":
                raw = ast.literal_eval(node.value)
                if isinstance(raw, dict):
                    for k, v in raw.items():
                        if k in values:
                            values[k] = bool(v)
    return profile, values


def detect_profile(values: Dict[str, bool]) -> str:
    for name, (_, preset) in all_profiles().items():
        if all(values.get(k, False) == v for k, v in preset.items()
               if k not in OVERLAY_KEYS):
            return name
    return "custom"


def save_config(values: Dict[str, bool], profile: str | None = None, path: Path | None = None) -> Path:
    cfg_path = path or default_config_path()
    resolved_profile = profile or detect_profile(values)
    lines: List[str] = [
        "# DaveOS build configuration.",
        "# Edit by hand or run `python3 tools/configurator/daveos_config.py` (TUI)",
        "# or `tools/configurator/macos/DaveOSConfigurator.app` (macOS GUI).",
        "",
        f'PROFILE = "{resolved_profile}"',
        "",
        "CONFIG = {",
    ]
    for cat in CATEGORIES:
        lines.append(f"    # {cat}")
        for opt in OPTIONS:
            if opt.category == cat:
                val = "True" if values.get(opt.key, False) else "False"
                lines.append(f'    "{opt.key}": {val},')
        lines.append("")
    if lines[-1] == "":
        lines.pop()
    lines.extend([
        "}",
        "",
        "def cfg(name):",
        f"    if name in ({', '.join(map(json.dumps, DEFAULT_OFF_KEYS))}):",
        "        return CONFIG.get(name, False)",
        "    if CONFIG.get(\"kernel_safety\", False) and name in (",
        "        \"kmod_demo\",",
        "        \"pkg_chromium\",",
        "        \"pkg_wasm\",",
        "        \"kernel_wifi\",",
        "    ):",
        "        return False",
        "    return CONFIG.get(name, True)",
        "",
    ])
    cfg_path.write_text("\n".join(lines), encoding="utf-8")
    return cfg_path
