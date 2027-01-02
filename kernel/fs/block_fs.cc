#include "block_fs.h"

#include "cmdline.h"
#include "dev_registry.h"
#include "ext4.h"
#include "pmm.h"
#include "procfs.h"
#include "safety.h"
#include "sdhci.h"
#include "squashfs.h"
#include "sysfs.h"
#include "cgroup.h"

#include <new>
#include <span>
#include <stdio.h>

namespace {

size_t root_cache_slots() {
  size_t slots = Ext4Fs::k_default_cache_slots;
#if defined(DAVEOS_BOARD_RPI4)
  /* Keep repeated launches of large SD binaries and their libraries hot. */
  slots = Ext4Fs::k_max_cache_slots;
#endif
  /* Allow same-kernel cache comparisons on either SD or virtio root. */
  const char* p = Cmdline::value("daveos.ext4_cache_mb");
  if (p && *p >= '0' && *p <= '9') {
    constexpr size_t per_mib = (1u << 20) / PAGE_SIZE;
    size_t mb = 0;
    while (*p >= '0' && *p <= '9') {
      mb = mb * 10 + (*p++ - '0');
      if (mb >= Ext4Fs::k_max_cache_slots / per_mib) {
        mb = Ext4Fs::k_max_cache_slots / per_mib;
        break;
      }
    }
    slots = mb * per_mib;
  }
  /* Cache frames are pinned until unmount; leave room for user processes. */
  size_t budget = pmm.free_count() / 8;
  return slots < budget ? slots : budget;
}

}  // namespace

#if defined(DAVEOS_BOARD_RPI4)
/* The root PartitionView borrows its disk. Keep its owner alongside the
 * other boot devices, without a guarded local static before scheduler.init. */
static std::unique_ptr<SdhciDisk> g_mmc_whole;
#endif
std::unique_ptr<BlockDevice> g_block_dev;
std::unique_ptr<BlockDevice> g_ram_dev;
bool g_ramdisk_is_root = false;
bool g_service_root_boot = false;

void block_fs_init() {
  /* Boot skips C++ global constructors; materialize vtables for Filesystem. */
  new (&ext4fs) Ext4Fs();
  new (&ext4fs_ram) Ext4Fs();
  new (&procfs) ProcFs();
  new (&sysfs) SysFs();
  new (&cgroupfs) CgroupFs();
#if DAVEOS_CONFIG_SQUASHFS
  new (&squashfs) SquashFs();
#endif
  g_root_fs = nullptr;
  g_root_fstype = nullptr;

  g_ramdisk_is_root = false;
#if defined(DAVEOS_BOARD_RPI4)
  /* Only partition 2 is a root candidate. Never mount the boot disk itself.
   * The safety overlay leaves the SD host unused: this SoC has no SMMU for
   * that DMA master, so root is the ramdisk. */
  g_block_dev.reset();
  if (kSafetyBuild) {
    /* DMA stays off. PIO-read partition 2 into RAM, then boot that copy. */
    printf("block_fs: safety overlay loads SD into ramdisk\n");
    g_mmc_whole = SdhciDisk::probe();
    if (g_mmc_whole) {
      uint8_t mbr[BLOCK_SIZE]{};
      if (g_mmc_whole->read(0, std::span<uint8_t>{mbr, BLOCK_SIZE})) {
        if (mbr[510] == 0x55 && mbr[511] == 0xaa) {
          const uint8_t* e = mbr + 446 + 1 * 16; /* partition 2 */
          uint32_t start = static_cast<uint32_t>(e[8]) |
                           (static_cast<uint32_t>(e[9]) << 8) |
                           (static_cast<uint32_t>(e[10]) << 16) |
                           (static_cast<uint32_t>(e[11]) << 24);
          uint32_t count = static_cast<uint32_t>(e[12]) |
                           (static_cast<uint32_t>(e[13]) << 8) |
                           (static_cast<uint32_t>(e[14]) << 16) |
                           (static_cast<uint32_t>(e[15]) << 24);
          if (e[4] == 0x83 && start != 0 && count != 0 &&
              start < g_mmc_whole->block_count() &&
              count <= g_mmc_whole->block_count() - start) {
            PartitionView part(g_mmc_whole.get(), start, count);
            uint32_t ram_blocks = count;
            if ((ram_blocks % 8u) != 0) {
              ram_blocks += 8u - (ram_blocks % 8u);
            }
            auto ram = RamDisk::create(ram_blocks);
            if (ram) {
              uint8_t buf[BLOCK_SIZE];
              bool copied = true;
              for (uint32_t i = 0; i < count; i++) {
                if (!part.read(i, std::span<uint8_t>{buf, BLOCK_SIZE}) ||
                    !ram->write(i, std::span<const uint8_t>{buf, BLOCK_SIZE})) {
                  copied = false;
                  break;
                }
              }
              if (copied) {
                g_block_dev = std::move(ram);
                g_ramdisk_is_root = true;
                printf("rootfs: ramdisk copy of SD partition 2\n");
              }
            }
          }
        }
      }
    }
    if (!g_block_dev) {
      printf("rootfs: SD ramdisk copy unavailable\n");
    }
  } else {
    printf("block_fs: sdhci\n");
    g_mmc_whole = SdhciDisk::probe();
    if (g_mmc_whole) {
      uint8_t mbr[BLOCK_SIZE]{};
      if (g_mmc_whole->read(0, std::span<uint8_t>{mbr, BLOCK_SIZE})) {
        if (mbr[510] == 0x55 && mbr[511] == 0xaa) {
          const uint8_t* e = mbr + 446 + 1 * 16; /* partition 2 */
          uint32_t start = static_cast<uint32_t>(e[8]) |
                           (static_cast<uint32_t>(e[9]) << 8) |
                           (static_cast<uint32_t>(e[10]) << 16) |
                           (static_cast<uint32_t>(e[11]) << 24);
          uint32_t count = static_cast<uint32_t>(e[12]) |
                           (static_cast<uint32_t>(e[13]) << 8) |
                           (static_cast<uint32_t>(e[14]) << 16) |
                           (static_cast<uint32_t>(e[15]) << 24);
          if (e[4] == 0x83 && start != 0 && count != 0 &&
              start < g_mmc_whole->block_count() &&
              count <= g_mmc_whole->block_count() - start) {
            g_block_dev.reset(new (std::nothrow)
                                  PartitionView(g_mmc_whole.get(), start, count));
          }
        }
      }
      if (g_block_dev) {
        printf("rootfs: using SD partition 2\n");
      } else {
        printf("rootfs: SD partition 2 unavailable\n");
      }
    }
  }
#else
  if (!g_service_root_boot) {
    g_block_dev = DevRegistry::probe_block();
  }
#endif
  g_ram_dev = RamDisk::create(2048); /* 1 MiB side disk or fallback root */
  // Don't even probe virtio-blk, filesystem magic, or enter format/fallback.
  if (g_service_root_boot) return;
  if (!g_block_dev) {
    if (!g_ram_dev) {
      return;
    }
    printf("block_fs: ramdisk fallback\n");
    g_block_dev = std::move(g_ram_dev);
    g_ramdisk_is_root = true;
  }

  auto try_mount_root = [](BlockDevice& dev) -> bool {
    size_t slots = g_ramdisk_is_root ? Ext4Fs::k_default_cache_slots
                                     : root_cache_slots();
    if (ext4fs.mount(dev, slots)) {
      g_root_fs = &ext4fs;
      g_root_fstype = "ext4";
      printf("rootfs: ext4 cache=%u bulk=%u pages\n",
             (unsigned)ext4fs.cache_slots(), (unsigned)ext4fs.bulk_pages());
      return true;
    }
#if DAVEOS_CONFIG_SQUASHFS
    if (squashfs.mount(dev)) {
      g_root_fs = &squashfs;
      g_root_fstype = "squashfs";
      printf("rootfs: squashfs\n");
      return true;
    }
#endif
    return false;
  };

  if (!try_mount_root(*g_block_dev)) {
#if defined(DAVEOS_BOARD_RPI4)
    /* An SD read error can look like a blank filesystem. Only the newly
     * allocated RAM disk may be formatted on this board. */
    const bool preserve = !g_ramdisk_is_root;
#else
    /* Never wipe a volume that already carries a recognizable magic. */
    bool preserve = Ext4Fs::probe_super(*g_block_dev);
#if DAVEOS_CONFIG_SQUASHFS
    if (!preserve) {
      preserve = SquashFs::probe_super(*g_block_dev);
    }
#endif
#endif
    if (preserve) {
      printf("rootfs: mount failed; refusing to format disk\n");
      g_block_dev = std::move(g_ram_dev);
      if (!g_block_dev) {
        return;
      }
      g_ramdisk_is_root = true;
    }
    if (!ext4fs.format(*g_block_dev)) {
      g_block_dev.reset();
      g_ram_dev.reset();
      g_root_fs = nullptr;
      g_root_fstype = nullptr;
      return;
    }
    g_root_fs = &ext4fs;
    g_root_fstype = "ext4";
  }
  /* Side RamDisk stays unmounted until userland `mount /dev/ramdisk …`. */
}
