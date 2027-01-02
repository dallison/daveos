#include "blkopen.h"

#include "daveos_syscalls.h"
#include "block_fs.h"
#include "ext4.h"
#include "loop.h"
#include "mbr.h"
#include "module.h"
#include "ns.h"
#include "thread.h"
#include "uaccess.h"
#include "vfs.h"

#include <new>
#include <stdio.h>
#include <string.h>

namespace {

constexpr size_t kMaxNodes = 40;

struct DiskKind {
  uint32_t disk_rdev;
  uint32_t part_base;
  const char* prefix;
};

constexpr DiskKind kDiskKinds[] = {
    {VFS_RDEV_VDA, VFS_RDEV_VDA_PART_BASE, "vda"},
    {VFS_RDEV_RAMDISK, VFS_RDEV_RAMDISK_PART_BASE, "ramdisk"},
    {VFS_RDEV_SDA, VFS_RDEV_SDA_PART_BASE, "sda"},
};

const DiskKind* disk_kind(uint32_t disk_rdev) {
  for (const DiskKind& k : kDiskKinds) {
    if (k.disk_rdev == disk_rdev) {
      return &k;
    }
  }
  return nullptr;
}

struct Node {
  uint32_t rdev = 0;
  BlockDevice* dev = nullptr;
  char name[16] = {};
  KRefPtr<BlockBinding> pin; /* owned disk or slice of one */
  Module* owner = nullptr;   /* loadable module that registered the disk */
  BlockNodes::ScanPartitions scan = nullptr;
  bool present = false;

  bool partition() const { return pin && pin->partition(); }
};

Node g_nodes[kMaxNodes];
size_t g_n = 0;

Node* find_node(uint32_t rdev) {
  for (size_t i = 0; i < g_n; i++) {
    if (g_nodes[i].present && g_nodes[i].rdev == rdev) {
      return &g_nodes[i];
    }
  }
  return nullptr;
}

Node* alloc_node() {
  for (size_t i = 0; i < g_n; i++) {
    if (!g_nodes[i].present) {
      return &g_nodes[i];
    }
  }
  if (g_n >= kMaxNodes) {
    return nullptr;
  }
  return &g_nodes[g_n++];
}

void register_whole(uint32_t rdev, BlockDevice* dev, const char* name) {
  if (dev == nullptr || name == nullptr) {
    return;
  }
  Node* n = find_node(rdev);
  if (n == nullptr) {
    n = alloc_node();
  }
  if (n == nullptr) {
    return;
  }
  n->rdev = rdev;
  n->dev = dev;
  snprintf(n->name, sizeof(n->name), "%s", name);
  n->pin.reset();
  n->owner = ModuleTable::lifecycle_owner();
  n->scan = nullptr;
  n->present = true;
}

KStatus ensure_block_node(const char* name, uint32_t rdev) {
  char path[32];
  snprintf(path, sizeof(path), "/dev/%s", name);
  /* Idempotent: existing node is fine. */
  auto existing = vfs.lookup(path, nullptr, true);
  if (existing && existing->kind() == VnodeKind::Block) {
    const uint32_t actual = existing->fs() && existing->fs_id()
                                ? existing->fs()->inode_rdev(existing->fs_id())
                                : existing->rdev();
    return actual == rdev ? kok() : kerr(KError::Exist);
  }
  return vfs.mknod(path, nullptr, VFS_S_IFBLK | 0666, rdev);
}

bool is_part_of(const Node& node, const DiskKind& kind) {
  return node.present && node.partition() && node.rdev >= kind.part_base &&
         node.rdev < kind.part_base + VFS_PART_MAX;
}

void clear_parts(const DiskKind& kind) {
  for (size_t i = 0; i < g_n; i++) {
    if (is_part_of(g_nodes[i], kind)) g_nodes[i] = Node{};
  }
}

}  // namespace

BlockOpenDevice::BlockOpenDevice(BlockDevice* dev, uint32_t rdev, int flags,
                                 KRefPtr<BlockBinding> pin, Module* owner)
    : pin_(std::move(pin)), owner_(owner), dev_(dev), rdev_(rdev), flags_(flags) {
  if (pin_) ++pin_->disk().opens_;
  if (LoopCtl::is_loop(rdev)) {
    loop_ = static_cast<LoopDevice*>(dev);
    loop_generation_ = loop_->generation();
  }
}

bool BlockOpenDevice::stale() const {
  return (pin_ && pin_->removed()) ||
         (loop_ && (loop_->retiring() || loop_->generation() != loop_generation_));
}

BlockOpenDevice::~BlockOpenDevice() {
  if (pin_ && --pin_->disk().opens_ == 0) pin_->disk().claimed_ = false;
  if (owner_ != nullptr) ModuleTable::put(owner_);
}

KStatus BlockOpenDevice::claim_volume() {
  if (!pin_ || pin_->removed() || pin_->device() != dev_) return kerr(KError::Inval);
  auto& disk = pin_->disk();
  if (disk.claimed_ || disk.opens_ != 1) return kerr(KError::Busy);
  disk.claimed_ = true;
  return kok();
}

KResult<int64_t> BlockOpenDevice::read(uintptr_t user_buf, size_t len) {
  if (stale()) return kerr_t<int64_t>(KError::Io);
  PollWaitScope unwind;
  auto loop_pin = KRefPtr<LoopDevice>::share(loop_);
  if (dev_ == nullptr || user_buf == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_WRONLY) {
    return kerr_t<int64_t>(KError::Inval);
  }
  const uint64_t bytes =
      static_cast<uint64_t>(dev_->block_count()) * dev_->block_size();
  if (pos_ >= bytes || len == 0) {
    return int64_t{0};
  }
  if (len > bytes - pos_) {
    len = static_cast<size_t>(bytes - pos_);
  }
  /* Sector-aligned path for the common dd/bs=512 case. */
  if ((pos_ % BLOCK_SIZE) == 0 && (len % BLOCK_SIZE) == 0) {
    uint32_t sector = static_cast<uint32_t>(pos_ / BLOCK_SIZE);
    uint32_t count = static_cast<uint32_t>(len / BLOCK_SIZE);
    auto* tmp = new (std::nothrow) uint8_t[len];
    if (tmp == nullptr) {
      return kerr_t<int64_t>(KError::Nomem);
    }
    if (auto st = dev_->read_sectors(sector, count, tmp); !st) {
      delete[] tmp;
      return kerr_t<int64_t>(st.error());
    }
    if (!UAccess::copyout(user_buf, tmp, len)) {
      delete[] tmp;
      return kerr_t<int64_t>(KError::Fault);
    }
    delete[] tmp;
    pos_ += len;
    return static_cast<int64_t>(len);
  }
  /* Byte-granular: read containing sectors. */
  size_t done = 0;
  while (done < len) {
    uint32_t sector = static_cast<uint32_t>(pos_ / BLOCK_SIZE);
    size_t off = static_cast<size_t>(pos_ % BLOCK_SIZE);
    uint8_t blk[BLOCK_SIZE];
    if (auto st = dev_->read(sector, std::span<uint8_t>{blk, BLOCK_SIZE}); !st) {
      return done > 0 ? static_cast<int64_t>(done) : kerr_t<int64_t>(st.error());
    }
    size_t chunk = BLOCK_SIZE - off;
    if (chunk > len - done) {
      chunk = len - done;
    }
    if (!UAccess::copyout(user_buf + done, blk + off, chunk)) {
      return done > 0 ? static_cast<int64_t>(done)
                      : kerr_t<int64_t>(KError::Fault);
    }
    pos_ += chunk;
    done += chunk;
  }
  return static_cast<int64_t>(done);
}

KResult<int64_t> BlockOpenDevice::write(uintptr_t user_buf, size_t len) {
  if (stale()) return kerr_t<int64_t>(KError::Io);
  // One pin across the whole read-modify-write, including user faults.
  PollWaitScope unwind;
  auto loop_pin = KRefPtr<LoopDevice>::share(loop_);
  if (dev_ == nullptr || user_buf == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_RDONLY) {
    return kerr_t<int64_t>(KError::Inval);
  }
  const uint64_t bytes =
      static_cast<uint64_t>(dev_->block_count()) * dev_->block_size();
  if (pos_ >= bytes || len == 0) {
    return int64_t{0};
  }
  if (len > bytes - pos_) {
    len = static_cast<size_t>(bytes - pos_);
  }
  if ((pos_ % BLOCK_SIZE) == 0 && (len % BLOCK_SIZE) == 0) {
    uint32_t sector = static_cast<uint32_t>(pos_ / BLOCK_SIZE);
    uint32_t count = static_cast<uint32_t>(len / BLOCK_SIZE);
    auto* tmp = new (std::nothrow) uint8_t[len];
    if (tmp == nullptr) {
      return kerr_t<int64_t>(KError::Nomem);
    }
    if (!UAccess::copyin(tmp, user_buf, len)) {
      delete[] tmp;
      return kerr_t<int64_t>(KError::Fault);
    }
    if (auto st = dev_->write_sectors(sector, count, tmp); !st) {
      delete[] tmp;
      return kerr_t<int64_t>(st.error());
    }
    delete[] tmp;
    pos_ += len;
    return static_cast<int64_t>(len);
  }
  size_t done = 0;
  while (done < len) {
    uint32_t sector = static_cast<uint32_t>(pos_ / BLOCK_SIZE);
    size_t off = static_cast<size_t>(pos_ % BLOCK_SIZE);
    uint8_t blk[BLOCK_SIZE];
    if (off != 0 || len - done < BLOCK_SIZE) {
      if (auto st = dev_->read(sector, std::span<uint8_t>{blk, BLOCK_SIZE});
          !st) {
        return done > 0 ? static_cast<int64_t>(done)
                        : kerr_t<int64_t>(st.error());
      }
    }
    size_t chunk = BLOCK_SIZE - off;
    if (chunk > len - done) {
      chunk = len - done;
    }
    if (!UAccess::copyin(blk + off, user_buf + done, chunk)) {
      return done > 0 ? static_cast<int64_t>(done)
                      : kerr_t<int64_t>(KError::Fault);
    }
    if (auto st = dev_->write(sector, std::span<const uint8_t>{blk, BLOCK_SIZE});
        !st) {
      return done > 0 ? static_cast<int64_t>(done)
                      : kerr_t<int64_t>(st.error());
    }
    pos_ += chunk;
    done += chunk;
  }
  return static_cast<int64_t>(done);
}

KResult<int64_t> BlockOpenDevice::seek(int64_t offset, int whence) {
  if (stale()) return kerr_t<int64_t>(KError::Io);
  if (dev_ == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  const int64_t bytes = static_cast<int64_t>(
      static_cast<uint64_t>(dev_->block_count()) * dev_->block_size());
  int64_t next = 0;
  if (whence == 0) { /* SEEK_SET */
    next = offset;
  } else if (whence == 1) { /* SEEK_CUR */
    next = static_cast<int64_t>(pos_) + offset;
  } else if (whence == 2) { /* SEEK_END */
    next = bytes + offset;
  } else {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (next < 0 || next > bytes) {
    return kerr_t<int64_t>(KError::Inval);
  }
  pos_ = static_cast<uint64_t>(next);
  return next;
}

KResult<int64_t> BlockOpenDevice::ioctl(unsigned long req, uintptr_t arg) {
  if (stale()) return kerr_t<int64_t>(KError::Io);
  if (dev_ == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (req == DAVEOS_BLKGETSIZE64) {
    uint64_t bytes =
        static_cast<uint64_t>(dev_->block_count()) * dev_->block_size();
    if (arg == 0 || !UAccess::copyout(arg, &bytes, sizeof(bytes))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    return int64_t{0};
  }
  if (req == DAVEOS_BLKSSZGET) {
    int ssz = static_cast<int>(dev_->block_size());
    if (arg == 0 || !UAccess::copyout(arg, &ssz, sizeof(ssz))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    return int64_t{0};
  }
  if (req == DAVEOS_BLKFLSBUF) {
    if (auto st = dev_->flush(); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{0};
  }
  if (req == DAVEOS_BLKRRPART) {
    if (!Ns::capable(Ns::init_user(), Ns::kCapSysAdmin)) {
      return kerr_t<int64_t>(KError::Perm);
    }
    if (pin_ && pin_->claimed()) return kerr_t<int64_t>(KError::Busy);
    /* opens_ counts this device; refuse while any other fd has the disk. */
    if (pin_ && pin_->disk().opens_ > 1) return kerr_t<int64_t>(KError::Busy);
    if (auto st = BlockNodes::rescan_mbr(rdev_, dev_); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{0};
  }
  if (loop_) {
    auto result = LoopCtl::ioctl(rdev_, req, arg);
    if (result && (req == DAVEOS_LOOP_SET_PATH || req == DAVEOS_LOOP_SET_FD ||
                   req == DAVEOS_LOOP_CLR_FD)) {
      loop_generation_ = loop_->generation();
      pos_ = 0;
    }
    return result;
  }
  return kerr_t<int64_t>(KError::Inval);
}

uint32_t BlockOpenDevice::mode() const { return VFS_S_IFBLK | 0666; }

KStatus BlockOpenDevice::fill_status(DaveWireStatus* out) const {
  if (out == nullptr || dev_ == nullptr) {
    return kerr(KError::Inval);
  }
  memset(out, 0, sizeof(*out));
  out->device = 1;
  out->inode = rdev_;
  out->hard_link_count = 1;
  out->mode = mode();
  out->rdev = rdev_;
  out->size = static_cast<uint64_t>(dev_->block_count()) * dev_->block_size();
  return kok();
}

namespace BlockNodes {

void init_disks() {
  for (size_t i = 0; i < g_n; ++i) g_nodes[i] = Node{};
  g_n = 0;
  if (g_block_dev) {
    if (g_ramdisk_is_root) {
      register_whole(VFS_RDEV_RAMDISK, g_block_dev.get(), "ramdisk");
    } else {
      register_whole(VFS_RDEV_VDA, g_block_dev.get(), "vda");
    }
  }
  if (!g_ramdisk_is_root && g_ram_dev) {
    register_whole(VFS_RDEV_RAMDISK, g_ram_dev.get(), "ramdisk");
  }
}

BlockDevice* lookup(uint32_t rdev, KRefPtr<BlockBinding>* pin, Module** owner) {
  Node* n = find_node(rdev);
  if (!n || (n->pin && !pin)) return nullptr;
  if (pin) *pin = n->pin;
  if (owner) *owner = n->owner;
  return n->dev;
}

KStatus register_disk(const char* name, uint32_t rdev, BlockDevice* dev) {
  if (name == nullptr || name[0] == '\0' || dev == nullptr) {
    return kerr(KError::Inval);
  }
  if (disk_kind(rdev) == nullptr) {
    return kerr(KError::Inval);
  }
  if (find_node(rdev)) return kerr(KError::Busy);
  register_whole(rdev, dev, name);
  if (find_node(rdev) == nullptr) {
    return kerr(KError::Nomem);
  }
  return kok();
}

KStatus register_plain(const char* name, uint32_t rdev, BlockDevice* dev) {
  if (name == nullptr || name[0] == '\0' || dev == nullptr) {
    return kerr(KError::Inval);
  }
  if (find_node(rdev)) return kerr(KError::Busy);
  register_whole(rdev, dev, name);
  if (find_node(rdev) == nullptr) {
    return kerr(KError::Nomem);
  }
  return kok();
}

void unregister_disk(uint32_t rdev) {
  const DiskKind* kind = disk_kind(rdev);
  if (kind != nullptr) {
    clear_parts(*kind);
  }
  Node* n = find_node(rdev);
  if (n == nullptr) {
    return;
  }
  if (n->pin) n->pin->remove();
  *n = Node{};
}

/* Build the table before replacing it. Creating a /dev node can sleep, so
 * never retain a Node* across it or publish into a replacement generation. */
static KStatus install_partitions(const DiskKind& kind, BlockDevice* disk,
                                  const KRefPtr<BlockBinding>& pin,
                                  const DaveosPartitionTable& table) {
  static_assert(VFS_PART_MAX == DAVEOS_PARTITION_SLOTS);
  Node* disk_node = find_node(kind.disk_rdev);
  Module* owner = disk_node != nullptr ? disk_node->owner : nullptr;
  // Never trust a driver-supplied range, even when the driver also owns I/O.
  const uint32_t blocks = disk->block_count();
  size_t needed = 0;
  for (const auto& slot : table.slots) {
    if (!slot.start && !slot.count) continue;
    if (!slot.start || !slot.count || slot.start >= blocks ||
        slot.count > blocks - slot.start) return kerr(KError::Inval);
    ++needed;
  }
  Node parts[VFS_PART_MAX]{};
  for (uint32_t i = 0; i < VFS_PART_MAX; i++) {
    const auto& slot = table.slots[i];
    if (!slot.count) continue;
    auto view = std::unique_ptr<PartitionView>(
        new (std::nothrow) PartitionView(disk, slot.start, slot.count));
    if (!view) {
      return kerr(KError::Nomem);
    }
    Node* n = &parts[i];
    n->rdev = kind.part_base + i;
    snprintf(n->name, sizeof(n->name), "%s%u", kind.prefix, i + 1);
    n->dev = view.get();
    /* Every partition view lives in a BlockBinding, even for a borrowed
     * disk: an open BlockOpenDevice holds the binding, so a rescan that
     * drops the node cannot free the view under it. */
    n->pin = KRefPtr<BlockBinding>::adopt(new (std::nothrow) BlockBinding(
        std::move(view), pin, /*partition=*/true));
    n->owner = owner;
    if (!n->pin) return kerr(KError::Nomem);
    n->present = true;
    if (auto st = ensure_block_node(n->name, n->rdev); !st) {
      return st;
    }
  }
  Node* current = find_node(kind.disk_rdev);
  if (!current || current->dev != disk || current->pin != pin) {
    return kerr(KError::Io);
  }
  if (pin && pin->claimed()) return kerr(KError::Busy);
  // Reserve space before dropping any old view. No sleeps until publication.
  size_t available = kMaxNodes - g_n;
  for (size_t i = 0; i < g_n; ++i) {
    if (!g_nodes[i].present || is_part_of(g_nodes[i], kind)) ++available;
  }
  if (needed > available) return kerr(KError::Nomem);
  clear_parts(kind);
  for (auto& part : parts) {
    if (part.present) *alloc_node() = std::move(part);
  }
  return kok();
}

KStatus register_owned_disk(const char* name, uint32_t rdev,
                            std::unique_ptr<BlockDevice> dev,
                            const DaveosPartitionTable& table,
                            ScanPartitions scan) {
  const DiskKind* kind = disk_kind(rdev);
  if (!dev || !scan || !name || !kind) return kerr(KError::Inval);
  if (auto st = ensure_block_node(name, rdev); !st) return st;
  auto pin = KRefPtr<BlockBinding>::adopt(
      new (std::nothrow) BlockBinding(std::move(dev)));
  if (!pin) return kerr(KError::Nomem);
  if (auto st = register_disk(name, rdev, pin->device()); !st) return st;
  Node* node = find_node(rdev);
  node->pin = pin;
  node->scan = scan;
  auto st = install_partitions(*kind, pin->device(), pin, table);
  if (!st && !pin->removed()) unregister_disk(rdev);
  return st;
}

KStatus rescan_mbr(uint32_t disk_rdev, BlockDevice* expected) {
  PollWaitScope unwind;
  const DiskKind* kind = disk_kind(disk_rdev);
  const Node* node = find_node(disk_rdev);
  if (!kind || !node || !node->dev) return kerr(KError::Inval);
  auto pin = node->pin;
  auto* dev = node->dev;
  auto scan = node->scan;
  if (pin && pin->claimed()) return kerr(KError::Busy);
  if (expected && dev != expected) return kerr(KError::Io);
  DaveosPartitionTable table{};
  if (scan) {
    if (auto st = scan(*dev, table); !st) return st;
  } else {
    uint8_t mbr[BLOCK_SIZE];
    if (auto st = dev->read(0, std::span<uint8_t>{mbr, BLOCK_SIZE}); !st) {
      return st;
    }
    table = parse_mbr(mbr, dev->block_count());
  }
  if (pin && pin->removed()) return kerr(KError::Io);
  return install_partitions(*kind, dev, pin, table);
}

size_t entry_count() {
  size_t n = 0;
  for (size_t i = 0; i < g_n; i++) {
    if (g_nodes[i].present && g_nodes[i].dev != nullptr) {
      n++;
    }
  }
  return n;
}

bool entry_at(size_t index, Entry* out) {
  if (out == nullptr) {
    return false;
  }
  size_t seen = 0;
  for (size_t i = 0; i < g_n; i++) {
    if (!g_nodes[i].present || g_nodes[i].dev == nullptr) {
      continue;
    }
    if (seen == index) {
      out->name = g_nodes[i].name; /* stable while node present */
      out->dev = g_nodes[i].dev;
      out->rdev = g_nodes[i].rdev;
      out->pin = g_nodes[i].pin;
      return true;
    }
    seen++;
  }
  return false;
}

}  // namespace BlockNodes
