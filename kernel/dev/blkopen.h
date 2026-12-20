#pragma once

#include "block.h"
#include "device.h"
#include "kresult.h"

#include <cstdint>
#include <memory>

/*
 * Open-file backend for a BlockDevice (/dev/vda, /dev/ramdisk, partitions).
 * Byte-oriented read/write/seek; sector ioctls for size and MBR rescan.
 */
class BlockOpenDevice : public Device {
 public:
  BlockOpenDevice(BlockDevice* dev, uint32_t rdev, int flags);

  [[nodiscard]] BlockDevice* block() const { return dev_; }
  [[nodiscard]] uint32_t rdev() const { return rdev_; }

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> seek(int64_t offset, int whence) override;
  [[nodiscard]] KResult<int64_t> ioctl(unsigned long req, uintptr_t arg) override;
  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] bool seekable() const override { return true; }
  [[nodiscard]] KStatus fill_status(DaveWireStatus* out) const override;

 private:
  BlockDevice* dev_ = nullptr;
  uint32_t rdev_ = 0;
  int flags_ = 0;
  uint64_t pos_ = 0;
};

/*
 * Maps well-known block rdevs to BlockDevice instances and owns partition
 * slices created from an MBR rescan.
 */
namespace BlockNodes {

void init_disks();
[[nodiscard]] BlockDevice* lookup(uint32_t rdev);
/*
 * Register a hot-plugged whole disk (e.g. USB). |dev| must outlive the
 * registration until unregister_disk. Creates no /dev node by itself.
 */
[[nodiscard]] KStatus register_disk(const char* name, uint32_t rdev,
                                    BlockDevice* dev);
/* Register a whole disk that has no MBR partition scheme (loop devices). */
[[nodiscard]] KStatus register_plain(const char* name, uint32_t rdev,
                                     BlockDevice* dev);
/* Drop a whole disk and its partition slices. */
void unregister_disk(uint32_t rdev);
/* Re-read DOS MBR on |disk_rdev| and (re)create partition devices + /dev nodes. */
[[nodiscard]] KStatus rescan_mbr(uint32_t disk_rdev);
/* Sysfs / blkid: whole disks plus active partitions. */
struct Entry {
  const char* name;
  BlockDevice* dev;
  uint32_t rdev;
};
[[nodiscard]] size_t entry_count();
[[nodiscard]] bool entry_at(size_t index, Entry* out);

}  // namespace BlockNodes
