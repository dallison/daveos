#pragma once

#include "block.h"

#include <memory>

extern std::unique_ptr<BlockDevice> g_block_dev; /* root block device */
extern std::unique_ptr<BlockDevice> g_ram_dev;   /* 1 MiB RamDisk (owned) */
/* True when the RamDisk is also the root device (no virtio). */
extern bool g_ramdisk_is_root;
/* QEMU service boot reserves the disk for PID 1's private mount grant. */
extern bool g_service_root_boot;

void block_fs_init();
