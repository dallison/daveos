# DaveOS build configuration.
# Edit by hand or run `python3 tools/configurator/daveos_config.py` (TUI)
# or `tools/configurator/macos/DaveOSConfigurator.app` (macOS GUI).

PROFILE = "custom"

CONFIG = {
    # Kernel Subsystems
    "kernel_tcp": True,
    "kernel_udp": True,
    "kernel_ipv6": True,
    "kernel_packet": True,
    "kernel_wifi": True,
    "kernel_usb_xhci": True,
    "kernel_sound": True,
    "kernel_squashfs": True,
    "kernel_davefs": True,
    "kernel_loop": True,
    "kernel_sysvipc": True,
    "kernel_bpf": True,
    "kernel_services": False,

    # Safety
    "kernel_safety": False,

    # Kernel Modules (.ko)
    "kmod_virtio_net": True,
    "kmod_hdmi": True,
    "kmod_usb_storage": True,
    "kmod_dbus": True,
    "kmod_gpio": True,
    "kmod_i2c": True,
    "kmod_spi": True,
    "kmod_demo": True,

    # Services (Adastra)
    "svc_adastra": True,
    "svc_syslogd": True,
    "svc_network": True,
    "svc_ntp": True,
    "svc_sshd": True,
    "svc_telnetd": True,
    "svc_ftpd": True,
    "svc_davewm": True,
    "svc_x11": True,
    "svc_dbus": False,
    "svc_wayland": True,
    "svc_netd": False,
    "svc_netnic": False,

    # Dev Tools & Languages
    "pkg_devtools": True,
    "pkg_python": False,
    "pkg_java": False,
    "pkg_aikido": True,
    "pkg_wasm": True,

    # Editors & Apps
    "pkg_vim": True,
    "pkg_ed": True,
    "pkg_curio_apps": True,
    "pkg_bbc": True,
    "pkg_doom": True,
    "pkg_chromium": True,
    "pkg_doom": True,
    "pkg_chromium": False,

    # Networking
    "pkg_curl": True,
    "pkg_wget": True,
    "pkg_net_tools": True,

    # Compression
    "pkg_compression": True,

    # Utilities & Demos
    "pkg_text_utils": True,
    "pkg_sys_utils": True,
    "pkg_perf": True,
    "pkg_demos": True,
}

def cfg(name):
    if name in ("kernel_safety", "kernel_services", "svc_netd", "svc_netnic"):
        return CONFIG.get(name, False)
    if CONFIG.get("kernel_safety", False) and name in (
        "kmod_demo",
        "pkg_chromium",
        "pkg_wasm",
        "kernel_wifi",
    ):
        return False
    return CONFIG.get(name, True)
