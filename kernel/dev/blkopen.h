#pragma once

#include "block.h"
#include "device.h"
#include "kref.h"
#include "kresult.h"
#include "partition_table.h"

#include <cstdint>
#include <memory>
#include <utility>

struct Module;

/* Pins a registry-owned device rather than its reusable rdev. A partition
 * keeps its original disk alive even across BLKRRPART and unplug. */
class BlockBinding {
 public:
  void ref() { ++refs_; }
  void put() {
    if (--refs_ == 0) delete this;
  }
  explicit BlockBinding(std::unique_ptr<BlockDevice> dev,
                        KRefPtr<BlockBinding> parent = {},
                        bool partition = false)
      : parent_(std::move(parent)), dev_(std::move(dev)),
        partition_(partition || parent_ != nullptr) {}
  BlockDevice* device() const { return dev_.get(); }
  bool partition() const { return partition_; }
  bool removed() const { return parent_ ? parent_->removed_ : removed_; }
  void remove() { removed_ = true; }

  // All partition generations share one disk-wide open count. This includes
  // old partition descriptors retained across a table rescan. The kernel
  // lock serializes open/claim/close; none of those transitions sleeps.
  bool claimed() const { return parent_ ? parent_->claimed_ : claimed_; }

 private:
  friend class BlockOpenDevice;
  BlockBinding& disk() { return parent_ ? *parent_ : *this; }
  KRefPtr<BlockBinding> parent_;
  std::unique_ptr<BlockDevice> dev_;
  bool partition_ = false;
  unsigned refs_ = 1;
  unsigned opens_ = 0;
  bool claimed_ = false;
  bool removed_ = false;
};

/*
 * Open-file backend for a BlockDevice (/dev/vda, /dev/ramdisk, partitions).
 * Byte-oriented read/write/seek; sector ioctls for size and MBR rescan.
 */
class BlockOpenDevice : public Device {
 public:
  BlockOpenDevice(BlockDevice* dev, uint32_t rdev, int flags,
                  KRefPtr<BlockBinding> pin = {}, Module* owner = nullptr);
  ~BlockOpenDevice() override;
  // Only a fresh, unpublished file for a registry-owned disk may claim it.
  [[nodiscard]] KStatus claim_volume();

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
  [[nodiscard]] bool stale() const;
  class LoopDevice* loop_ = nullptr;  // static slot, reusable backing
  uint64_t loop_generation_ = 0;
  KRefPtr<BlockBinding> pin_;
  Module* owner_ = nullptr; /* module pin, put() in destructor */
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
/* Callers retaining a raw pointer indefinitely (builtin filesystem mounts)
 * cannot borrow a removable service disk. */
[[nodiscard]] BlockDevice* lookup(uint32_t rdev,
                                  KRefPtr<BlockBinding>* pin = nullptr,
                                  Module** owner = nullptr);
/*
 * Register a hot-plugged whole disk (e.g. USB). |dev| must outlive the
 * registration until unregister_disk. Creates no /dev node by itself.
 */
[[nodiscard]] KStatus register_disk(const char* name, uint32_t rdev,
                                    BlockDevice* dev);
/* The driver supplies the initial layout and handles subsequent BLKRRPART
 * requests. The registry pins this generation throughout each scan. */
using ScanPartitions = KStatus (*)(BlockDevice&, DaveosPartitionTable&);
[[nodiscard]] KStatus register_owned_disk(const char* name, uint32_t rdev,
                                          std::unique_ptr<BlockDevice> dev,
                                          const DaveosPartitionTable& table,
                                          ScanPartitions scan);
/* Register a whole disk that has no MBR partition scheme (loop devices). */
[[nodiscard]] KStatus register_plain(const char* name, uint32_t rdev,
                                     BlockDevice* dev);
/* Drop a whole disk and its partition slices. */
void unregister_disk(uint32_t rdev);
/* Re-read DOS MBR on |disk_rdev| and (re)create partition devices + /dev nodes. */
[[nodiscard]] KStatus rescan_mbr(uint32_t disk_rdev,
                                 BlockDevice* expected = nullptr);
/* Sysfs / blkid: whole disks plus active partitions. */
struct Entry {
  const char* name;
  BlockDevice* dev;
  uint32_t rdev;
  KRefPtr<BlockBinding> pin;
};
[[nodiscard]] size_t entry_count();
[[nodiscard]] bool entry_at(size_t index, Entry* out);

}  // namespace BlockNodes
