#include "blkopen.h"

#include "daveos_syscalls.h"
#include "davefs.h"
#include "ext4.h"
#include "loop.h"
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
  std::unique_ptr<PartitionView> part; /* slice of a borrowed disk */
  KRefPtr<BlockBinding> pin; /* owned disk or slice of one */
  bool present = false;

  bool partition() const { return part || (pin && pin->partition()); }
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
  n->part.reset();
  n->pin.reset();
  n->present = true;
}

uint32_t read_le32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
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

void clear_parts(uint32_t disk_rdev, uint32_t part_base) {
  for (size_t i = 0; i < g_n; i++) {
    if (!g_nodes[i].present || !g_nodes[i].partition()) {
      continue;
    }
    if (g_nodes[i].rdev >= part_base &&
        g_nodes[i].rdev < part_base + VFS_PART_MAX) {
      g_nodes[i].part.reset();
      g_nodes[i].pin.reset();
      g_nodes[i].dev = nullptr;
      g_nodes[i].present = false;
      g_nodes[i].name[0] = '\0';
      g_nodes[i].rdev = 0;
    }
    (void)disk_rdev;
  }
}

}  // namespace

BlockOpenDevice::BlockOpenDevice(BlockDevice* dev, uint32_t rdev, int flags,
                                 KRefPtr<BlockBinding> pin)
    : pin_(std::move(pin)), dev_(dev), rdev_(rdev), flags_(flags) {
  if (pin_) ++pin_->disk().opens_;
}

BlockOpenDevice::~BlockOpenDevice() {
  if (pin_ && --pin_->disk().opens_ == 0) pin_->disk().claimed_ = false;
}

KStatus BlockOpenDevice::claim_volume() {
  if (!pin_ || pin_->removed() || pin_->device() != dev_) return kerr(KError::Inval);
  auto& disk = pin_->disk();
  if (disk.claimed_ || disk.opens_ != 1) return kerr(KError::Busy);
  disk.claimed_ = true;
  return kok();
}

KResult<int64_t> BlockOpenDevice::read(uintptr_t user_buf, size_t len) {
  if (pin_ && pin_->removed()) return kerr_t<int64_t>(KError::Io);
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
  if (pin_ && pin_->removed()) return kerr_t<int64_t>(KError::Io);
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
  if (pin_ && pin_->removed()) return kerr_t<int64_t>(KError::Io);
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
  if (pin_ && pin_->removed()) return kerr_t<int64_t>(KError::Io);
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
    if (pin_ && pin_->claimed()) return kerr_t<int64_t>(KError::Busy);
    if (auto st = BlockNodes::rescan_mbr(rdev_, dev_); !st) {
      return kerr_t<int64_t>(st.error());
    }
    return int64_t{0};
  }
  if (LoopCtl::is_loop(rdev_)) {
    return LoopCtl::ioctl(rdev_, req, arg);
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

BlockDevice* lookup(uint32_t rdev, KRefPtr<BlockBinding>* pin) {
  Node* n = find_node(rdev);
  if (!n || (n->pin && !pin)) return nullptr;
  if (pin) *pin = n->pin;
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
    clear_parts(rdev, kind->part_base);
  }
  Node* n = find_node(rdev);
  if (n == nullptr) {
    return;
  }
  if (n->pin) n->pin->remove();
  n->pin.reset();
  n->part.reset();
  n->dev = nullptr;
  n->present = false;
  n->name[0] = '\0';
  n->rdev = 0;
}

/* Build the table before replacing it. Creating a /dev node can sleep, so
 * never retain a Node* across it or publish into a replacement generation. */
static KStatus install_mbr(const DiskKind& kind, BlockDevice* disk,
                           const KRefPtr<BlockBinding>& pin, const uint8_t* mbr) {
  Node parts[VFS_PART_MAX]{};
  const bool dos = mbr[510] == 0x55 && mbr[511] == 0xaa && mbr[450] != 0xee;
  const uint32_t disk_blocks = disk->block_count();
  for (uint32_t i = 0; dos && i < VFS_PART_MAX; i++) {
    const uint8_t* e = mbr + 446 + i * 16;
    uint8_t type = e[4];
    uint32_t start = read_le32(e + 8);
    uint32_t count = read_le32(e + 12);
    if (type == 0 || count == 0) {
      continue;
    }
    if (start == 0 || start >= disk_blocks || count > disk_blocks - start) {
      continue;
    }
    auto view = std::unique_ptr<PartitionView>(
        new (std::nothrow) PartitionView(disk, start, count));
    if (!view) {
      return kerr(KError::Nomem);
    }
    Node* n = &parts[i];
    n->rdev = kind.part_base + i;
    snprintf(n->name, sizeof(n->name), "%s%u", kind.prefix, i + 1);
    n->dev = view.get();
    if (pin) {
      n->pin = KRefPtr<BlockBinding>::adopt(
          new (std::nothrow) BlockBinding(std::move(view), pin));
      if (!n->pin) return kerr(KError::Nomem);
    } else {
      n->part = std::move(view);
    }
    n->present = true;
    if (auto st = ensure_block_node(n->name, n->rdev); !st) {
      return st;
    }
  }
  Node* current = find_node(kind.disk_rdev);
  if (!current || current->dev != disk || current->pin != pin) {
    return kerr(KError::Io);
  }
  clear_parts(kind.disk_rdev, kind.part_base);
  for (auto& part : parts) {
    if (!part.present) continue;
    Node* n = alloc_node();
    if (!n) return kerr(KError::Nomem);
    *n = std::move(part);
  }
  return kok();
}

KStatus register_owned_disk(const char* name, uint32_t rdev,
                            std::unique_ptr<BlockDevice> dev,
                            const uint8_t* mbr) {
  const DiskKind* kind = disk_kind(rdev);
  if (!dev || !mbr || !name || !kind) return kerr(KError::Inval);
  if (auto st = ensure_block_node(name, rdev); !st) return st;
  auto pin = KRefPtr<BlockBinding>::adopt(
      new (std::nothrow) BlockBinding(std::move(dev)));
  if (!pin) return kerr(KError::Nomem);
  if (auto st = register_disk(name, rdev, pin->device()); !st) return st;
  find_node(rdev)->pin = pin;
  auto st = install_mbr(*kind, pin->device(), pin, mbr);
  if (!st && !pin->removed()) unregister_disk(rdev);
  return st;
}

KStatus rescan_mbr(uint32_t disk_rdev, BlockDevice* expected) {
  PollWaitScope unwind;
  const DiskKind* kind = disk_kind(disk_rdev);
  KRefPtr<BlockBinding> pin;
  BlockDevice* dev = lookup(disk_rdev, &pin);
  if (!kind || !dev) return kerr(KError::Inval);
  if (pin && pin->claimed()) return kerr(KError::Busy);
  if (expected && dev != expected) return kerr(KError::Io);
  uint8_t mbr[BLOCK_SIZE];
  if (auto st = dev->read(0, std::span<uint8_t>{mbr, BLOCK_SIZE}); !st) {
    return st;
  }
  if (pin && pin->removed()) return kerr(KError::Io);
  return install_mbr(*kind, dev, pin, mbr);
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
