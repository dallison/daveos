#pragma once

/*
 * /proc/blkid — one line per block device whose superblock is recognized:
 *
 *   NAME<TAB>TYPE<TAB>UUID<TAB>LABEL
 *
 * NAME is the kernel's block name (vda for the virtio root disk, ramdisk for
 * the 1 MiB RamDisk). TYPE is ext4, squashfs, or davefs. UUID and LABEL are
 * empty when the filesystem does not carry them (davefs and squashfs have
 * neither). Labels are copied with non-printable bytes replaced by '?', so
 * each line has exactly three tabs.
 */

#include <stddef.h>

namespace Blkid {

[[nodiscard]] size_t format_devices(char* buf, size_t buflen);

}  // namespace Blkid
