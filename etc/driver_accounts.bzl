"""Stable UID/GID pairs for driver bindings, including pre-mount drivers."""

load("@bazel_skylib//rules:write_file.bzl", "write_file")

# These IDs persist on disk. Never derive them from the build configuration,
# launch order, or a user-supplied executable name. Each NIC has its own slot.
_DRIVERS = [
    ("DAVEOS_SERVICE_CLASS_GPIO", "drv-gpio", 200),
    ("DAVEOS_SERVICE_CLASS_BENCH", "drv-bench", 201),
    ("DAVEOS_SERVICE_CLASS_NET", "drv-net", 202),
    ("DAVEOS_SERVICE_CLASS_FS", "drv-sqfs", 203),
    ("DAVEOS_SERVICE_CLASS_EXT4", "drv-ext4", 204),
    ("DAVEOS_SERVICE_CLASS_RAMFB", "drv-fb", 205),
    ("DAVEOS_SERVICE_CLASS_USB_STORAGE", "drv-usb", 206),
    ("DAVEOS_SERVICE_CLASS_VIRTIO_BLK", "drv-blk", 207),
    ("DAVEOS_SERVICE_CLASS_VIRTIO_SND", "drv-snd", 208),
    ("DAVEOS_SERVICE_CLASS_LOOP", "drv-loop", 209),
    ("DAVEOS_SERVICE_CLASS_VIRTIO_INPUT", "drv-input", 210),
    ("DAVEOS_SERVICE_CLASS_USB_XHCI", "drv-xhci", 211),
    ("DAVEOS_SERVICE_CLASS_USB_BUS", "drv-usb-bus", 212),
    ("DAVEOS_SERVICE_CLASS_USB_HID", "drv-usb-hid", 213),
    ("DAVEOS_NETNIC_BIND(0)", "drv-nic0", 220),
    ("DAVEOS_NETNIC_BIND(1)", "drv-nic1", 221),
    ("DAVEOS_NETNIC_BIND(2)", "drv-nic2", 222),
    ("DAVEOS_NETNIC_BIND(3)", "drv-nic3", 223),
]

def driver_accounts():
    """Generate both the bootstrap lookup and the guest's locked accounts."""
    rows = {"passwd": [], "group": [], "shadow": []}
    cases = []
    names = {}
    ids = {}
    for binding, name, uid in _DRIVERS:
        if not name.startswith("drv-") or name in names or uid in ids or uid < 200 or uid >= 300:
            fail("Invalid or duplicate driver account: %s (%d)" % (name, uid))
        names[name] = True
        ids[uid] = True
        cases.append("    case %s: return %d;" % (binding, uid))
        rows["passwd"].append("%s:x:%d:%d:DaveOS driver:/nonexistent:/bin/false" % (name, uid, uid))
        rows["group"].append("%s:x:%d:" % (name, uid))
        rows["shadow"].append("%s:*:19755:0:99999:7:::" % name)
    for db, entries in rows.items():
        native.genrule(
            name = "driver_" + db,
            srcs = [db],
            outs = ["accounts/" + db],
            cmd = "cat $< > $@ && cat >> $@ <<'EOF'\n" + "\n".join(entries) + "\nEOF\n",
        )
    write_file(
        name = "driver_ids",
        out = "driver_ids.h",
        content = [
            "#pragma once",
            '#include "service_protocol.h"',
            "namespace daveos::service {",
            "static_assert(DAVEOS_NETNIC_MAX == 4);",
            "constexpr unsigned driver_id(unsigned binding) {",
            "  switch (binding) {",
        ] + cases + [
            "    default: return 0;",
            "  }",
            "}",
            "}  // namespace daveos::service",
            "",
        ],
    )
