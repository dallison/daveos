#include "davefs.h"

#include "cgroup.h"
#include "cmdline.h"
#include "daveos_syscalls.h"
#include "landlock.h"
#include "dev_registry.h"
#include "ext4.h"
#include "squashfs.h"
#include "pmm.h"
#include "procfs.h"
#include "safety.h"
#include "sdhci.h"
#include "sysfs.h"
#include "thread.h"
#include "timer.h"
#include "uaccess.h"
#include "virtio_blk.h"

#include <new>
#include <stdio.h>
#include <string.h>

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

std::string_view skip_slashes(std::string_view path) {
  while (!path.empty() && path.front() == '/') {
    path.remove_prefix(1);
  }
  return path;
}

std::string_view next_component(std::string_view* path) {
  *path = skip_slashes(*path);
  if (path->empty()) {
    return {};
  }
  size_t slash = path->find('/');
  std::string_view comp;
  if (slash == std::string_view::npos) {
    comp = *path;
    *path = {};
  } else {
    comp = path->substr(0, slash);
    *path = path->substr(slash + 1);
  }
  return comp;
}

int64_t now_ns_lo() { return static_cast<int64_t>(timer.realtime_ns()); }

}  // namespace

DaveFs davefs{};
DaveFs davefs_ram{};
#if defined(DAVEOS_BOARD_RPI4)
/* The root PartitionView borrows its disk. Keep its owner alongside the
 * other boot devices, without a guarded local static before scheduler.init. */
static std::unique_ptr<SdhciDisk> g_mmc_whole;
#endif
std::unique_ptr<BlockDevice> g_block_dev;
std::unique_ptr<BlockDevice> g_ram_dev;
bool g_ramdisk_is_root = false;

KStatus DaveFs::read_block(uint32_t block, uint8_t* buf) const {
  return dev_->read(block, std::span<uint8_t>{buf, BLOCK_SIZE});
}

KStatus DaveFs::write_block(uint32_t block, const uint8_t* buf) {
  return dev_->write(block, std::span<const uint8_t>{buf, BLOCK_SIZE});
}

KStatus DaveFs::sync() {
  if (dev_ == nullptr) {
    return kok();
  }
  return dev_->flush();
}

KStatus DaveFs::read_super(DaveFsSuper* sb) const {
  uint8_t blk[BLOCK_SIZE];
  if (auto st = read_block(0, blk); !st) {
    return st;
  }
  memcpy(sb, blk, sizeof(*sb));
  return kok();
}

KStatus DaveFs::write_super(const DaveFsSuper& sb) {
  uint8_t blk[BLOCK_SIZE];
  memset(blk, 0, sizeof(blk));
  memcpy(blk, &sb, sizeof(sb));
  return write_block(0, blk);
}

KStatus DaveFs::read_inode(uint32_t ino, DaveFsInode* out) const {
  if (ino == 0 || ino >= sb_.ninodes) {
    return kerr(KError::Inval);
  }
  uint32_t index = ino;
  uint32_t block = sb_.inode_start + index / DAVEFS_INODES_PER_BLOCK;
  uint32_t slot = index % DAVEFS_INODES_PER_BLOCK;
  uint8_t blk[BLOCK_SIZE];
  if (auto st = read_block(block, blk); !st) {
    return st;
  }
  memcpy(out, blk + slot * DAVEFS_INODE_SIZE, sizeof(*out));
  return kok();
}

KStatus DaveFs::write_inode(uint32_t ino, const DaveFsInode& in) {
  if (ino == 0 || ino >= sb_.ninodes) {
    return kerr(KError::Inval);
  }
  uint32_t index = ino;
  uint32_t block = sb_.inode_start + index / DAVEFS_INODES_PER_BLOCK;
  uint32_t slot = index % DAVEFS_INODES_PER_BLOCK;
  uint8_t blk[BLOCK_SIZE];
  if (auto st = read_block(block, blk); !st) {
    return st;
  }
  memcpy(blk + slot * DAVEFS_INODE_SIZE, &in, sizeof(in));
  return write_block(block, blk);
}

uint32_t DaveFs::bitmap_blocks() const {
  if (sb_.bitmap_blocks != 0) {
    return sb_.bitmap_blocks;
  }
  /* Legacy images: single bitmap at block 1. */
  return 1;
}

KStatus DaveFs::bitmap_set(uint32_t block, bool used) {
  if (block >= sb_.nblocks) {
    return kerr(KError::Inval);
  }
  uint32_t bm_blocks = bitmap_blocks();
  uint32_t bm_index = block / DAVEFS_BITS_PER_BITMAP_BLOCK;
  if (bm_index >= bm_blocks) {
    return kerr(KError::Inval);
  }
  uint32_t bm_block = 1 + bm_index;
  uint32_t bit_in_bm = block % DAVEFS_BITS_PER_BITMAP_BLOCK;
  uint32_t byte = bit_in_bm / 8;
  uint32_t bit = bit_in_bm % 8;
  uint8_t bitmap[BLOCK_SIZE];
  if (auto st = read_block(bm_block, bitmap); !st) {
    return st;
  }
  if (used) {
    bitmap[byte] = static_cast<uint8_t>(bitmap[byte] | (1u << bit));
  } else {
    bitmap[byte] = static_cast<uint8_t>(bitmap[byte] & ~(1u << bit));
  }
  return write_block(bm_block, bitmap);
}

KResult<uint32_t> DaveFs::alloc_block() {
  uint32_t bm_blocks = bitmap_blocks();
  uint8_t bitmap[BLOCK_SIZE];
  uint32_t cached_bm = ~0u;
  uint32_t start = free_hint_;
  if (start < sb_.data_start || start >= sb_.nblocks) {
    start = sb_.data_start;
  }
  for (int pass = 0; pass < 2; pass++) {
    uint32_t begin = (pass == 0) ? start : sb_.data_start;
    uint32_t end = (pass == 0) ? sb_.nblocks : start;
    for (uint32_t b = begin; b < end; b++) {
      uint32_t bm_index = b / DAVEFS_BITS_PER_BITMAP_BLOCK;
      if (bm_index >= bm_blocks) {
        break;
      }
      if (bm_index != cached_bm) {
        if (auto st = read_block(1 + bm_index, bitmap); !st) {
          return kerr_t<uint32_t>(st.error());
        }
        cached_bm = bm_index;
      }
      uint32_t bit_in_bm = b % DAVEFS_BITS_PER_BITMAP_BLOCK;
      uint32_t byte = bit_in_bm / 8;
      uint32_t bit = bit_in_bm % 8;
      if ((bitmap[byte] & (1u << bit)) != 0) {
        continue;
      }
      bitmap[byte] = static_cast<uint8_t>(bitmap[byte] | (1u << bit));
      if (auto st = write_block(1 + bm_index, bitmap); !st) {
        return kerr_t<uint32_t>(st.error());
      }
      uint8_t zero[BLOCK_SIZE];
      memset(zero, 0, sizeof(zero));
      if (auto st = write_block(b, zero); !st) {
        return kerr_t<uint32_t>(st.error());
      }
      free_hint_ = (b + 1 < sb_.nblocks) ? b + 1 : sb_.data_start;
      return b;
    }
  }
  return kerr_t<uint32_t>(KError::Nomem);
}

KStatus DaveFs::free_block(uint32_t block) {
  if (block < sb_.data_start || block >= sb_.nblocks) {
    return kerr(KError::Inval);
  }
  if (auto st = bitmap_set(block, false); !st) {
    return st;
  }
  if (block < free_hint_) {
    free_hint_ = block;
  }
  return kok();
}

KResult<uint32_t> DaveFs::alloc_inode(uint32_t mode) {
  for (uint32_t ino = 1; ino < sb_.ninodes; ino++) {
    DaveFsInode node{};
    if (auto st = read_inode(ino, &node); !st) {
      return kerr_t<uint32_t>(st.error());
    }
    if (node.mode == 0) {
      memset(&node, 0, sizeof(node));
      node.mode = mode;
      node.nlink = 0;
      node.mtime_ns_lo = static_cast<uint32_t>(now_ns_lo());
      if (auto st = write_inode(ino, node); !st) {
        return kerr_t<uint32_t>(st.error());
      }
      return ino;
    }
  }
  return kerr_t<uint32_t>(KError::Nomem);
}

KStatus DaveFs::free_inode_blocks(DaveFsInode* inode) {
  for (uint32_t d = 0; d < DAVEFS_DIRECT; d++) {
    if (inode->direct[d] != 0) {
      (void)free_block(inode->direct[d]);
      inode->direct[d] = 0;
    }
  }
  auto free_ptr_block = [&](uint32_t block) {
    if (block == 0) {
      return;
    }
    uint8_t blk[BLOCK_SIZE];
    if (auto st = read_block(block, blk); st) {
      for (uint32_t i = 0; i < DAVEFS_INDIRECT_PTRS; i++) {
        uint32_t ptr = 0;
        memcpy(&ptr, blk + i * sizeof(uint32_t), sizeof(ptr));
        if (ptr != 0) {
          (void)free_block(ptr);
        }
      }
    }
    (void)free_block(block);
  };
  free_ptr_block(inode->indirect);
  inode->indirect = 0;
  /* Files reuse parent_ino as double-indirect and triple as triple-indirect. */
  if ((inode->mode & VFS_S_IFMT) != VFS_S_IFDIR) {
    auto free_dbl = [&](uint32_t dbl_block) {
      if (dbl_block == 0) {
        return;
      }
      uint8_t dbl[BLOCK_SIZE];
      if (auto st = read_block(dbl_block, dbl); st) {
        for (uint32_t i = 0; i < DAVEFS_INDIRECT_PTRS; i++) {
          uint32_t mid = 0;
          memcpy(&mid, dbl + i * sizeof(uint32_t), sizeof(mid));
          free_ptr_block(mid);
        }
      }
      (void)free_block(dbl_block);
    };
    free_dbl(inode->parent_ino);
    inode->parent_ino = 0;
    auto free_trpl = [&](uint32_t trip_block) {
      if (trip_block == 0) {
        return;
      }
      uint8_t top[BLOCK_SIZE];
      if (auto st = read_block(trip_block, top); st) {
        for (uint32_t i = 0; i < DAVEFS_INDIRECT_PTRS; i++) {
          uint32_t dbl = 0;
          memcpy(&dbl, top + i * sizeof(uint32_t), sizeof(dbl));
          free_dbl(dbl);
        }
      }
      (void)free_block(trip_block);
    };
    free_trpl(inode->triple);
    inode->triple = 0;
    if (inode->quad != 0) {
      uint8_t qtop[BLOCK_SIZE];
      if (auto st = read_block(inode->quad, qtop); st) {
        for (uint32_t i = 0; i < DAVEFS_INDIRECT_PTRS; i++) {
          uint32_t trip = 0;
          memcpy(&trip, qtop + i * sizeof(uint32_t), sizeof(trip));
          free_trpl(trip);
        }
      }
      (void)free_block(inode->quad);
      inode->quad = 0;
    }
  }
  return kok();
}

KStatus DaveFs::inode_bmap(DaveFsInode* inode, uint32_t file_block, bool alloc,
                           uint32_t* block_out) {
  if (file_block >= DAVEFS_MAX_FILE_BLOCKS) {
    return kerr(KError::Nomem);
  }
  if (file_block < DAVEFS_DIRECT) {
    if (inode->direct[file_block] != 0) {
      *block_out = inode->direct[file_block];
      return kok();
    }
    if (!alloc) {
      return kerr(KError::Fault);
    }
    auto b = alloc_block();
    if (!b) {
      return kerr(b.error());
    }
    inode->direct[file_block] = *b;
    *block_out = *b;
    return kok();
  }

  auto map_in_ptr_block = [&](uint32_t* ptr_block, uint32_t idx) -> KStatus {
    if (*ptr_block == 0) {
      if (!alloc) {
        return kerr(KError::Fault);
      }
      auto b = alloc_block();
      if (!b) {
        return kerr(b.error());
      }
      uint8_t zero[BLOCK_SIZE];
      memset(zero, 0, sizeof(zero));
      if (auto st = write_block(*b, zero); !st) {
        (void)free_block(*b);
        return st;
      }
      *ptr_block = *b;
    }
    uint8_t blk[BLOCK_SIZE];
    if (auto st = read_block(*ptr_block, blk); !st) {
      return st;
    }
    uint32_t ptr = 0;
    memcpy(&ptr, blk + idx * sizeof(uint32_t), sizeof(ptr));
    if (ptr != 0) {
      *block_out = ptr;
      return kok();
    }
    if (!alloc) {
      return kerr(KError::Fault);
    }
    auto b = alloc_block();
    if (!b) {
      return kerr(b.error());
    }
    ptr = *b;
    memcpy(blk + idx * sizeof(uint32_t), &ptr, sizeof(ptr));
    if (auto st = write_block(*ptr_block, blk); !st) {
      (void)free_block(*b);
      return st;
    }
    *block_out = ptr;
    return kok();
  };

  uint32_t idx = file_block - DAVEFS_DIRECT;
  if (idx < DAVEFS_INDIRECT_PTRS) {
    return map_in_ptr_block(&inode->indirect, idx);
  }

  if ((inode->mode & VFS_S_IFMT) == VFS_S_IFDIR) {
    return kerr(KError::Nomem);
  }
  idx -= DAVEFS_INDIRECT_PTRS;
  constexpr uint32_t k_dbl_span = DAVEFS_INDIRECT_PTRS * DAVEFS_INDIRECT_PTRS;
  if (idx < k_dbl_span) {
    /* Double-indirect: parent_ino holds the top pointer block. */
    uint32_t d1 = idx / DAVEFS_INDIRECT_PTRS;
    uint32_t d2 = idx % DAVEFS_INDIRECT_PTRS;
    if (inode->parent_ino == 0) {
      if (!alloc) {
        return kerr(KError::Fault);
      }
      auto b = alloc_block();
      if (!b) {
        return kerr(b.error());
      }
      uint8_t zero[BLOCK_SIZE];
      memset(zero, 0, sizeof(zero));
      if (auto st = write_block(*b, zero); !st) {
        (void)free_block(*b);
        return st;
      }
      inode->parent_ino = *b;
    }
    uint8_t top[BLOCK_SIZE];
    if (auto st = read_block(inode->parent_ino, top); !st) {
      return st;
    }
    uint32_t mid = 0;
    memcpy(&mid, top + d1 * sizeof(uint32_t), sizeof(mid));
    uint32_t mid_before = mid;
    if (auto st = map_in_ptr_block(&mid, d2); !st) {
      return st;
    }
    if (mid != mid_before) {
      memcpy(top + d1 * sizeof(uint32_t), &mid, sizeof(mid));
      if (auto st = write_block(inode->parent_ino, top); !st) {
        return st;
      }
    }
    return kok();
  }

  constexpr uint32_t k_trpl_span =
      DAVEFS_INDIRECT_PTRS * DAVEFS_INDIRECT_PTRS * DAVEFS_INDIRECT_PTRS;

  auto map_triple = [&](uint32_t* trip_root, uint32_t tidx) -> KStatus {
    uint32_t t1 = tidx / k_dbl_span;
    uint32_t rem = tidx % k_dbl_span;
    uint32_t t2 = rem / DAVEFS_INDIRECT_PTRS;
    uint32_t t3 = rem % DAVEFS_INDIRECT_PTRS;
    if (*trip_root == 0) {
      if (!alloc) {
        return kerr(KError::Fault);
      }
      auto b = alloc_block();
      if (!b) {
        return kerr(b.error());
      }
      uint8_t zero[BLOCK_SIZE];
      memset(zero, 0, sizeof(zero));
      if (auto st = write_block(*b, zero); !st) {
        (void)free_block(*b);
        return st;
      }
      *trip_root = *b;
    }
    uint8_t trip[BLOCK_SIZE];
    if (auto st = read_block(*trip_root, trip); !st) {
      return st;
    }
    uint32_t dbl = 0;
    memcpy(&dbl, trip + t1 * sizeof(uint32_t), sizeof(dbl));
    uint32_t dbl_before = dbl;
    if (dbl == 0) {
      if (!alloc) {
        return kerr(KError::Fault);
      }
      auto b = alloc_block();
      if (!b) {
        return kerr(b.error());
      }
      uint8_t zero[BLOCK_SIZE];
      memset(zero, 0, sizeof(zero));
      if (auto st = write_block(*b, zero); !st) {
        (void)free_block(*b);
        return st;
      }
      dbl = *b;
    }
    uint8_t midblk[BLOCK_SIZE];
    if (auto st = read_block(dbl, midblk); !st) {
      return st;
    }
    uint32_t leaf = 0;
    memcpy(&leaf, midblk + t2 * sizeof(uint32_t), sizeof(leaf));
    uint32_t leaf_before = leaf;
    if (auto st = map_in_ptr_block(&leaf, t3); !st) {
      return st;
    }
    if (leaf != leaf_before) {
      memcpy(midblk + t2 * sizeof(uint32_t), &leaf, sizeof(leaf));
      if (auto st = write_block(dbl, midblk); !st) {
        return st;
      }
    }
    if (dbl != dbl_before) {
      memcpy(trip + t1 * sizeof(uint32_t), &dbl, sizeof(dbl));
      if (auto st = write_block(*trip_root, trip); !st) {
        return st;
      }
    }
    return kok();
  };

  /* Triple-indirect. */
  idx -= k_dbl_span;
  if (idx < k_trpl_span) {
    return map_triple(&inode->triple, idx);
  }

  /* Quadruple-indirect. */
  idx -= k_trpl_span;
  uint32_t q1 = idx / k_trpl_span;
  uint32_t qrem = idx % k_trpl_span;
  if (inode->quad == 0) {
    if (!alloc) {
      return kerr(KError::Fault);
    }
    auto b = alloc_block();
    if (!b) {
      return kerr(b.error());
    }
    uint8_t zero[BLOCK_SIZE];
    memset(zero, 0, sizeof(zero));
    if (auto st = write_block(*b, zero); !st) {
      (void)free_block(*b);
      return st;
    }
    inode->quad = *b;
  }
  uint8_t qtop[BLOCK_SIZE];
  if (auto st = read_block(inode->quad, qtop); !st) {
    return st;
  }
  uint32_t trip = 0;
  memcpy(&trip, qtop + q1 * sizeof(uint32_t), sizeof(trip));
  uint32_t trip_before = trip;
  if (auto st = map_triple(&trip, qrem); !st) {
    return st;
  }
  if (trip != trip_before) {
    memcpy(qtop + q1 * sizeof(uint32_t), &trip, sizeof(trip));
    if (auto st = write_block(inode->quad, qtop); !st) {
      return st;
    }
  }
  return kok();
}

KStatus DaveFs::format(BlockDevice& dev, uint32_t ninodes) {
  uint32_t nblocks = dev.block_count();
  if (nblocks < 16) {
    return kerr(KError::Nomem);
  }
  uint32_t bm_blocks =
      (nblocks + DAVEFS_BITS_PER_BITMAP_BLOCK - 1) / DAVEFS_BITS_PER_BITMAP_BLOCK;
  if (bm_blocks == 0) {
    bm_blocks = 1;
  }
  /* Leave at least one data block after the inode table. */
  uint32_t const max_inode_blocks = nblocks - 1u - bm_blocks - 1u;
  uint32_t const ninodes_max = max_inode_blocks * DAVEFS_INODES_PER_BLOCK;
  if (ninodes_max < 2) {
    return kerr(KError::Nomem);
  }
  if (ninodes == 0) {
    /* ~1 inode per 64 blocks; keep a floor for tiny volumes. */
    ninodes = nblocks / 64u;
    if (ninodes < 256u) {
      ninodes = 256u;
    }
    if (ninodes > ninodes_max) {
      ninodes = ninodes_max;
    }
  }
  if (ninodes < 2 || ninodes > ninodes_max) {
    return kerr(KError::Inval);
  }
  uint32_t inode_blocks =
      (ninodes + DAVEFS_INODES_PER_BLOCK - 1) / DAVEFS_INODES_PER_BLOCK;
  uint32_t inode_start = 1 + bm_blocks;
  uint32_t data_start = inode_start + inode_blocks;
  if (data_start >= nblocks) {
    return kerr(KError::Nomem);
  }

  DaveFsSuper sb{};
  sb.magic = DAVEFS_MAGIC;
  sb.nblocks = nblocks;
  sb.ninodes = ninodes;
  sb.inode_start = inode_start;
  sb.data_start = data_start;
  sb.root_ino = DAVEFS_ROOT_INO;
  sb.bitmap_blocks = bm_blocks;

  dev_ = &dev;
  sb_ = sb;
  if (auto st = write_super(sb); !st) {
    unmount();
    return st;
  }

  uint8_t zero[BLOCK_SIZE];
  memset(zero, 0, sizeof(zero));
  for (uint32_t i = 0; i < bm_blocks; i++) {
    if (auto st = write_block(1 + i, zero); !st) {
      unmount();
      return st;
    }
  }
  for (uint32_t b = 0; b < data_start; b++) {
    if (auto st = bitmap_set(b, true); !st) {
      unmount();
      return st;
    }
  }

  for (uint32_t b = inode_start; b < data_start; b++) {
    if (auto st = write_block(b, zero); !st) {
      unmount();
      return st;
    }
  }

  DaveFsInode root{};
  root.mode = VFS_S_IFDIR | 0755;
  root.nlink = 1;
  root.size = 0;
  root.mtime_ns_lo = static_cast<uint32_t>(now_ns_lo());
  root.parent_ino = DAVEFS_ROOT_INO;
  if (auto st = write_inode(DAVEFS_ROOT_INO, root); !st) {
    unmount();
    return st;
  }
  free_hint_ = data_start;
  return kok();
}

KStatus DaveFs::mount(BlockDevice& dev) {
  DaveFsSuper sb{};
  dev_ = &dev;
  if (auto st = read_super(&sb); !st) {
    unmount();
    return st;
  }
  if (sb.magic != DAVEFS_MAGIC || sb.nblocks != dev.block_count() ||
      sb.root_ino != DAVEFS_ROOT_INO) {
    unmount();
    return kerr(KError::Inval);
  }
  uint32_t bm = sb.bitmap_blocks != 0 ? sb.bitmap_blocks : 1u;
  uint32_t need =
      (sb.nblocks + DAVEFS_BITS_PER_BITMAP_BLOCK - 1) / DAVEFS_BITS_PER_BITMAP_BLOCK;
  if (need == 0) {
    need = 1;
  }
  if (bm < need || sb.inode_start < 1 + bm || sb.data_start <= sb.inode_start ||
      sb.data_start >= sb.nblocks) {
    unmount();
    return kerr(KError::Inval);
  }
  sb_ = sb;
  free_hint_ = sb.data_start;
  return kok();
}

void DaveFs::unmount() {
  dev_ = nullptr;
  sb_ = {};
  free_hint_ = 0;
}

KResult<uint32_t> DaveFs::dir_lookup(uint32_t dir_ino,
                                     std::string_view name) const {
  DaveFsInode dir{};
  if (auto st = read_inode(dir_ino, &dir); !st) {
    return kerr_t<uint32_t>(st.error());
  }
  if ((dir.mode & VFS_S_IFMT) != VFS_S_IFDIR) {
    return kerr_t<uint32_t>(KError::Inval);
  }
  size_t nents = dir.size / sizeof(DaveFsDirent);
  for (size_t i = 0; i < nents; i++) {
    size_t off = i * sizeof(DaveFsDirent);
    uint32_t fblk = static_cast<uint32_t>(off / BLOCK_SIZE);
    uint32_t boff = static_cast<uint32_t>(off % BLOCK_SIZE);
    uint32_t phys = 0;
    DaveFsInode tmp = dir;
    if (auto st = const_cast<DaveFs*>(this)->inode_bmap(&tmp, fblk, false, &phys);
        !st) {
      continue;
    }
    uint8_t blk[BLOCK_SIZE];
    if (auto st = read_block(phys, blk); !st) {
      return kerr_t<uint32_t>(st.error());
    }
    DaveFsDirent ent{};
    memcpy(&ent, blk + boff, sizeof(ent));
    if (ent.ino == 0) {
      continue;
    }
    size_t len = 0;
    while (len < DAVEFS_NAME_MAX && ent.name[len] != '\0') {
      len++;
    }
    if (std::string_view{ent.name, len} == name) {
      return ent.ino;
    }
  }
  return kerr_t<uint32_t>(KError::NotFound);
}

KStatus DaveFs::dir_add(uint32_t dir_ino, std::string_view name,
                        uint32_t child_ino) {
  if (name.empty() || name.size() >= DAVEFS_NAME_MAX) {
    return kerr(KError::Inval);
  }
  DaveFsInode dir{};
  if (auto st = read_inode(dir_ino, &dir); !st) {
    return st;
  }
  if ((dir.mode & VFS_S_IFMT) != VFS_S_IFDIR) {
    return kerr(KError::Inval);
  }
  if (auto existing = dir_lookup(dir_ino, name); existing) {
    return kerr(KError::Exist);
  }

  size_t nents = dir.size / sizeof(DaveFsDirent);
  size_t slot = nents;
  for (size_t i = 0; i < nents; i++) {
    size_t off = i * sizeof(DaveFsDirent);
    uint32_t fblk = static_cast<uint32_t>(off / BLOCK_SIZE);
    uint32_t boff = static_cast<uint32_t>(off % BLOCK_SIZE);
    uint32_t phys = 0;
    if (auto st = inode_bmap(&dir, fblk, false, &phys); !st) {
      continue;
    }
    uint8_t blk[BLOCK_SIZE];
    if (auto st = read_block(phys, blk); !st) {
      return st;
    }
    DaveFsDirent ent{};
    memcpy(&ent, blk + boff, sizeof(ent));
    if (ent.ino == 0) {
      slot = i;
      break;
    }
  }

  size_t off = slot * sizeof(DaveFsDirent);
  uint32_t fblk = static_cast<uint32_t>(off / BLOCK_SIZE);
  uint32_t boff = static_cast<uint32_t>(off % BLOCK_SIZE);
  uint32_t phys = 0;
  if (auto st = inode_bmap(&dir, fblk, true, &phys); !st) {
    return st;
  }
  uint8_t blk[BLOCK_SIZE];
  if (auto st = read_block(phys, blk); !st) {
    return st;
  }
  DaveFsDirent ent{};
  ent.ino = child_ino;
  memset(ent.name, 0, sizeof(ent.name));
  memcpy(ent.name, name.data(), name.size());
  memcpy(blk + boff, &ent, sizeof(ent));
  if (auto st = write_block(phys, blk); !st) {
    return st;
  }
  size_t new_size = (slot + 1) * sizeof(DaveFsDirent);
  if (new_size > dir.size) {
    dir.size = static_cast<uint32_t>(new_size);
  }
  dir.mtime_ns_lo = static_cast<uint32_t>(now_ns_lo());
  if (auto st = write_inode(dir_ino, dir); !st) {
    return st;
  }
  DaveFsInode child{};
  if (auto st = read_inode(child_ino, &child); !st) {
    return st;
  }
  child.nlink++;
  return write_inode(child_ino, child);
}

KStatus DaveFs::dir_remove(uint32_t dir_ino, std::string_view name) {
  DaveFsInode dir{};
  if (auto st = read_inode(dir_ino, &dir); !st) {
    return st;
  }
  size_t nents = dir.size / sizeof(DaveFsDirent);
  for (size_t i = 0; i < nents; i++) {
    size_t off = i * sizeof(DaveFsDirent);
    uint32_t fblk = static_cast<uint32_t>(off / BLOCK_SIZE);
    uint32_t boff = static_cast<uint32_t>(off % BLOCK_SIZE);
    uint32_t phys = 0;
    if (auto st = inode_bmap(&dir, fblk, false, &phys); !st) {
      continue;
    }
    uint8_t blk[BLOCK_SIZE];
    if (auto st = read_block(phys, blk); !st) {
      return st;
    }
    DaveFsDirent ent{};
    memcpy(&ent, blk + boff, sizeof(ent));
    size_t len = 0;
    while (len < DAVEFS_NAME_MAX && ent.name[len] != '\0') {
      len++;
    }
    if (ent.ino == 0 || std::string_view{ent.name, len} != name) {
      continue;
    }
    uint32_t child_ino = ent.ino;
    ent.ino = 0;
    memset(ent.name, 0, sizeof(ent.name));
    memcpy(blk + boff, &ent, sizeof(ent));
    if (auto st = write_block(phys, blk); !st) {
      return st;
    }
    DaveFsInode child{};
    if (auto st = read_inode(child_ino, &child); !st) {
      return st;
    }
    if (child.nlink > 0) {
      child.nlink--;
    }
    if (child.nlink == 0) {
      Landlock::retire(this, child_ino);
      (void)free_inode_blocks(&child);
      memset(&child, 0, sizeof(child));
    }
    if (auto st = write_inode(child_ino, child); !st) {
      return st;
    }
    dir.mtime_ns_lo = static_cast<uint32_t>(now_ns_lo());
    return write_inode(dir_ino, dir);
  }
  return kerr(KError::NotFound);
}

KStatus DaveFs::walk_parent(std::string_view path, uint32_t* dir_ino,
                            std::string_view* name) const {
  path = skip_slashes(path);
  if (path.empty()) {
    return kerr(KError::Inval);
  }
  size_t last = std::string_view::npos;
  for (size_t i = 0; i < path.size(); i++) {
    if (path[i] == '/') {
      last = i;
    }
  }
  std::string_view parent_path;
  std::string_view leaf;
  if (last == std::string_view::npos) {
    parent_path = {};
    leaf = path;
  } else {
    parent_path = path.substr(0, last);
    leaf = path.substr(last + 1);
  }
  leaf = skip_slashes(leaf);
  if (leaf.empty() || leaf.size() >= DAVEFS_NAME_MAX) {
    return kerr(KError::Inval);
  }
  uint32_t dir = DAVEFS_ROOT_INO;
  if (!parent_path.empty()) {
    auto r = lookup(parent_path);
    if (!r) {
      return kerr(r.error());
    }
    dir = *r;
  }
  DaveFsInode node{};
  if (auto st = read_inode(dir, &node); !st) {
    return st;
  }
  if ((node.mode & VFS_S_IFMT) != VFS_S_IFDIR) {
    return kerr(KError::Inval);
  }
  *dir_ino = dir;
  *name = leaf;
  return kok();
}

KResult<uint32_t> DaveFs::lookup_at(uint32_t dir_ino,
                                    std::string_view rel) const {
  rel = skip_slashes(rel);
  if (rel.empty()) {
    return dir_ino;
  }
  uint32_t cur = dir_ino;
  while (!rel.empty()) {
    std::string_view comp = next_component(&rel);
    if (comp.empty() || comp == ".") {
      continue;
    }
    if (comp == "..") {
      DaveFsInode node{};
      if (auto st = read_inode(cur, &node); !st) {
        return kerr_t<uint32_t>(st.error());
      }
      if (node.parent_ino != 0) {
        cur = node.parent_ino;
      }
      continue;
    }
    auto next = dir_lookup(cur, comp);
    if (!next) {
      return next;
    }
    cur = *next;
  }
  return cur;
}

KResult<uint32_t> DaveFs::lookup(std::string_view path) const {
  return lookup_at(DAVEFS_ROOT_INO, path);
}

KStatus DaveFs::mkdir_at(uint32_t dir_ino, std::string_view name) {
  auto ino = alloc_inode(VFS_S_IFDIR | 0755);
  if (!ino) {
    return kerr(ino.error());
  }
  DaveFsInode child{};
  if (auto st = read_inode(*ino, &child); !st) {
    DaveFsInode empty{};
    (void)write_inode(*ino, empty);
    return st;
  }
  child.parent_ino = dir_ino;
  if (auto st = write_inode(*ino, child); !st) {
    DaveFsInode empty{};
    (void)write_inode(*ino, empty);
    return st;
  }
  if (auto st = dir_add(dir_ino, name, *ino); !st) {
    DaveFsInode empty{};
    (void)write_inode(*ino, empty);
    return st;
  }
  return kok();
}

KResult<uint32_t> DaveFs::create_file_at(uint32_t dir_ino,
                                         std::string_view name) {
  auto ino = alloc_inode(VFS_S_IFREG | 0644);
  if (!ino) {
    return kerr_t<uint32_t>(ino.error());
  }
  if (auto st = dir_add(dir_ino, name, *ino); !st) {
    DaveFsInode empty{};
    (void)write_inode(*ino, empty);
    return kerr_t<uint32_t>(st.error());
  }
  return *ino;
}

KResult<uint32_t> DaveFs::create_special_at(uint32_t dir_ino,
                                            std::string_view name,
                                            uint32_t mode, uint32_t rdev) {
  uint32_t type = mode & VFS_S_IFMT;
  if (type != VFS_S_IFCHR && type != VFS_S_IFBLK) {
    return kerr_t<uint32_t>(KError::Inval);
  }
  if (name.empty() || name.size() >= DAVEFS_NAME_MAX) {
    return kerr_t<uint32_t>(KError::Inval);
  }
  auto ino = alloc_inode(mode);
  if (!ino) {
    return kerr_t<uint32_t>(ino.error());
  }
  DaveFsInode node{};
  if (auto st = read_inode(*ino, &node); !st) {
    DaveFsInode empty{};
    (void)write_inode(*ino, empty);
    return kerr_t<uint32_t>(st.error());
  }
  node.direct[0] = rdev;
  node.size = 0;
  if (auto st = write_inode(*ino, node); !st) {
    DaveFsInode empty{};
    (void)write_inode(*ino, empty);
    return kerr_t<uint32_t>(st.error());
  }
  if (auto st = dir_add(dir_ino, name, *ino); !st) {
    DaveFsInode empty{};
    (void)write_inode(*ino, empty);
    return kerr_t<uint32_t>(st.error());
  }
  return *ino;
}

KResult<uint32_t> DaveFs::create_symlink_at(uint32_t dir_ino,
                                            std::string_view name,
                                            std::string_view target) {
  if (target.empty() || target.size() > DAVEFS_MAX_FILE_SIZE ||
      name.empty() || name.size() >= DAVEFS_NAME_MAX) {
    return kerr_t<uint32_t>(KError::Inval);
  }
  auto ino = alloc_inode(VFS_S_IFLNK | 0777);
  if (!ino) {
    return kerr_t<uint32_t>(ino.error());
  }
  if (auto st = dir_add(dir_ino, name, *ino); !st) {
    DaveFsInode empty{};
    (void)write_inode(*ino, empty);
    return kerr_t<uint32_t>(st.error());
  }
  auto n = write_kernel(*ino, 0, target.data(), target.size());
  if (!n || *n != target.size()) {
    (void)unlink_at(dir_ino, name);
    return kerr_t<uint32_t>(n ? KError::Nomem : n.error());
  }
  return *ino;
}

KStatus DaveFs::hardlink_at(uint32_t dir_ino, std::string_view name,
                            uint32_t target_ino) {
  DaveFsInode node{};
  if (auto st = read_inode(target_ino, &node); !st) {
    return st;
  }
  if (node.mode == 0 || (node.mode & VFS_S_IFMT) == VFS_S_IFDIR) {
    return kerr(KError::Inval);
  }
  return dir_add(dir_ino, name, target_ino);
}

KStatus DaveFs::truncate(uint32_t ino, uint32_t new_size) {
  DaveFsInode node{};
  if (auto st = read_inode(ino, &node); !st) {
    return st;
  }
  if ((node.mode & VFS_S_IFMT) != VFS_S_IFREG) {
    return kerr(KError::Inval);
  }
  if (new_size != 0) {
    return kerr(KError::Inval); /* only O_TRUNC to empty for now */
  }
  (void)free_inode_blocks(&node);
  node.size = 0;
  node.mtime_ns_lo = static_cast<uint32_t>(now_ns_lo());
  return write_inode(ino, node);
}

KStatus DaveFs::set_mode(uint32_t ino, uint32_t mode) {
  DaveFsInode node{};
  if (auto st = read_inode(ino, &node); !st) {
    return st;
  }
  if (node.mode == 0) {
    return kerr(KError::NotFound);
  }
  node.mode = (node.mode & VFS_S_IFMT) | (mode & 07777u);
  return write_inode(ino, node);
}

KStatus DaveFs::set_mtime(uint32_t ino, int64_t mtime_ns) {
  DaveFsInode node{};
  if (auto st = read_inode(ino, &node); !st) {
    return st;
  }
  if (node.mode == 0) {
    return kerr(KError::NotFound);
  }
  node.mtime_ns_lo = static_cast<uint32_t>(mtime_ns);
  return write_inode(ino, node);
}

KStatus DaveFs::unlink_at(uint32_t dir_ino, std::string_view name) {
  auto child = dir_lookup(dir_ino, name);
  if (!child) {
    return kerr(child.error());
  }
  DaveFsInode node{};
  if (auto st = read_inode(*child, &node); !st) {
    return st;
  }
  if ((node.mode & VFS_S_IFMT) == VFS_S_IFDIR && node.size > 0) {
    size_t nents = node.size / sizeof(DaveFsDirent);
    for (size_t i = 0; i < nents; i++) {
      size_t off = i * sizeof(DaveFsDirent);
      uint32_t fblk = static_cast<uint32_t>(off / BLOCK_SIZE);
      uint32_t boff = static_cast<uint32_t>(off % BLOCK_SIZE);
      uint32_t phys = 0;
      if (auto st = inode_bmap(&node, fblk, false, &phys); !st) {
        continue;
      }
      uint8_t blk[BLOCK_SIZE];
      if (auto st = read_block(phys, blk); !st) {
        return st;
      }
      DaveFsDirent ent{};
      memcpy(&ent, blk + boff, sizeof(ent));
      if (ent.ino != 0) {
        return kerr(KError::Inval);
      }
    }
  }
  return dir_remove(dir_ino, name);
}

KStatus DaveFs::mkdir(std::string_view path) {
  uint32_t parent = 0;
  std::string_view name;
  if (auto st = walk_parent(path, &parent, &name); !st) {
    return st;
  }
  return mkdir_at(parent, name);
}

KResult<uint32_t> DaveFs::create_file(std::string_view path) {
  uint32_t parent = 0;
  std::string_view name;
  if (auto st = walk_parent(path, &parent, &name); !st) {
    return kerr_t<uint32_t>(st.error());
  }
  return create_file_at(parent, name);
}

KStatus DaveFs::unlink(std::string_view path) {
  uint32_t parent = 0;
  std::string_view name;
  if (auto st = walk_parent(path, &parent, &name); !st) {
    return st;
  }
  return unlink_at(parent, name);
}

KStatus DaveFs::inode_status(uint32_t ino, DaveWireStatus* out) const {
  DaveFsInode node{};
  if (auto st = read_inode(ino, &node); !st) {
    return st;
  }
  if (node.mode == 0) {
    return kerr(KError::NotFound);
  }
  memset(out, 0, sizeof(*out));
  out->device = 2;
  out->inode = ino;
  out->size = node.size;
  out->hard_link_count = node.nlink == 0 ? 1 : node.nlink;
  out->modification_time_ns = node.mtime_ns_lo;
  out->access_time_ns = node.mtime_ns_lo;
  out->status_change_time_ns = node.mtime_ns_lo;
  out->mode = node.mode;
  uint32_t type = node.mode & VFS_S_IFMT;
  if (type == VFS_S_IFCHR || type == VFS_S_IFBLK) {
    out->rdev = node.direct[0];
  }
  return kok();
}

KStatus DaveFs::statfs(DaveOsStatFs* out) const {
  if (out == nullptr || !mounted()) {
    return kerr(KError::Inval);
  }
  uint64_t bfree = 0;
  uint32_t bm_blocks = bitmap_blocks();
  uint8_t bitmap[BLOCK_SIZE];
  uint32_t loaded = UINT32_MAX;
  for (uint32_t b = sb_.data_start; b < sb_.nblocks; b++) {
    uint32_t bm_index = b / DAVEFS_BITS_PER_BITMAP_BLOCK;
    uint32_t bit = b % DAVEFS_BITS_PER_BITMAP_BLOCK;
    if (bm_index >= bm_blocks) {
      break;
    }
    if (bm_index != loaded) {
      if (auto st = read_block(1 + bm_index, bitmap); !st) {
        return st;
      }
      loaded = bm_index;
    }
    if ((bitmap[bit / 8] & (1u << (bit % 8))) == 0) {
      bfree++;
    }
  }
  uint64_t ffree = 0;
  for (uint32_t ino = 1; ino < sb_.ninodes; ino++) {
    DaveFsInode node{};
    if (auto st = read_inode(ino, &node); !st) {
      return st;
    }
    if (node.mode == 0) {
      ffree++;
    }
  }
  memset(out, 0, sizeof(*out));
  out->bsize = BLOCK_SIZE;
  out->blocks = sb_.nblocks > sb_.data_start ? sb_.nblocks - sb_.data_start : 0;
  out->bfree = bfree;
  out->bavail = bfree;
  out->files = sb_.ninodes > 1 ? sb_.ninodes - 1 : 0;
  out->ffree = ffree;
  memcpy(out->fstype, "davefs", 7);
  return kok();
}

uint32_t DaveFs::inode_mode(uint32_t ino) const {
  DaveFsInode node{};
  if (!read_inode(ino, &node) || node.mode == 0) {
    return 0;
  }
  return node.mode;
}

uint32_t DaveFs::inode_rdev(uint32_t ino) const {
  DaveFsInode node{};
  if (!read_inode(ino, &node) || node.mode == 0) {
    return 0;
  }
  uint32_t type = node.mode & VFS_S_IFMT;
  if (type != VFS_S_IFCHR && type != VFS_S_IFBLK) {
    return 0;
  }
  return node.direct[0];
}

KResult<size_t> DaveFs::child_name(uint32_t dir_ino, uint32_t child_ino,
                                   char* out, size_t out_len) const {
  if (out_len == 0) {
    return kerr_t<size_t>(KError::Inval);
  }
  DaveFsInode dir{};
  if (auto st = read_inode(dir_ino, &dir); !st) {
    return kerr_t<size_t>(st.error());
  }
  if ((dir.mode & VFS_S_IFMT) != VFS_S_IFDIR) {
    return kerr_t<size_t>(KError::Inval);
  }
  size_t nents = dir.size / sizeof(DaveFsDirent);
  for (size_t i = 0; i < nents; i++) {
    size_t off = i * sizeof(DaveFsDirent);
    uint32_t fblk = static_cast<uint32_t>(off / BLOCK_SIZE);
    uint32_t boff = static_cast<uint32_t>(off % BLOCK_SIZE);
    uint32_t phys = 0;
    DaveFsInode tmp = dir;
    if (auto st = const_cast<DaveFs*>(this)->inode_bmap(&tmp, fblk, false, &phys);
        !st) {
      continue;
    }
    uint8_t blk[BLOCK_SIZE];
    if (auto st = read_block(phys, blk); !st) {
      return kerr_t<size_t>(st.error());
    }
    DaveFsDirent ent{};
    memcpy(&ent, blk + boff, sizeof(ent));
    if (ent.ino != child_ino) {
      continue;
    }
    size_t n = 0;
    while (n < DAVEFS_NAME_MAX && ent.name[n] != '\0') {
      n++;
    }
    if (n + 1 > out_len) {
      return kerr_t<size_t>(KError::Nomem);
    }
    if (n > 0) {
      memcpy(out, ent.name, n);
    }
    out[n] = '\0';
    return n;
  }
  return kerr_t<size_t>(KError::NotFound);
}

KResult<size_t> DaveFs::read_kernel(uint32_t ino, size_t offset, void* kbuf,
                                    size_t len) const {
  if (len == 0) {
    return size_t{0};
  }
  DaveFsInode node{};
  if (auto st = read_inode(ino, &node); !st) {
    return kerr_t<size_t>(st.error());
  }
  uint32_t type = node.mode & VFS_S_IFMT;
  if (type != VFS_S_IFREG && type != VFS_S_IFLNK) {
    return kerr_t<size_t>(KError::Inval);
  }
  auto* dst = static_cast<uint8_t*>(kbuf);
  memset(dst, 0, len);
  if (offset >= node.size) {
    return len;
  }
  size_t avail = node.size - offset;
  size_t want = len < avail ? len : avail;
  size_t done = 0;
  while (done < want) {
    size_t pos = offset + done;
    uint32_t fblk = static_cast<uint32_t>(pos / BLOCK_SIZE);
    uint32_t boff = static_cast<uint32_t>(pos % BLOCK_SIZE);
    size_t chunk = BLOCK_SIZE - boff;
    if (chunk > want - done) {
      chunk = want - done;
    }
    uint32_t phys = 0;
    DaveFsInode tmp = node;
    if (auto st = const_cast<DaveFs*>(this)->inode_bmap(&tmp, fblk, false, &phys);
        !st) {
      return kerr_t<size_t>(st.error());
    }
    uint8_t blk[BLOCK_SIZE];
    if (auto st = read_block(phys, blk); !st) {
      return kerr_t<size_t>(st.error());
    }
    memcpy(dst + done, blk + boff, chunk);
    done += chunk;
  }
  return len;
}

KResult<int64_t> DaveFs::read(uint32_t ino, size_t offset, uintptr_t user_buf,
                              size_t len) const {
  DaveFsInode node{};
  if (auto st = read_inode(ino, &node); !st) {
    return kerr_t<int64_t>(st.error());
  }
  if ((node.mode & VFS_S_IFMT) != VFS_S_IFREG) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (offset >= node.size || len == 0) {
    return int64_t{0};
  }
  size_t avail = node.size - offset;
  if (len > avail) {
    len = avail;
  }
  size_t done = 0;
  while (done < len) {
    size_t pos = offset + done;
    uint32_t fblk = static_cast<uint32_t>(pos / BLOCK_SIZE);
    uint32_t boff = static_cast<uint32_t>(pos % BLOCK_SIZE);
    size_t chunk = BLOCK_SIZE - boff;
    if (chunk > len - done) {
      chunk = len - done;
    }
    uint32_t phys = 0;
    DaveFsInode tmp = node;
    if (auto st = const_cast<DaveFs*>(this)->inode_bmap(&tmp, fblk, false, &phys);
        !st) {
      return kerr_t<int64_t>(st.error());
    }
    uint8_t blk[BLOCK_SIZE];
    if (auto st = read_block(phys, blk); !st) {
      return kerr_t<int64_t>(st.error());
    }
    if (!UAccess::copyout(user_buf + done, blk + boff, chunk)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    done += chunk;
  }
  return static_cast<int64_t>(done);
}

KResult<int64_t> DaveFs::write(uint32_t ino, size_t offset, uintptr_t user_buf,
                               size_t len) {
  DaveFsInode node{};
  if (auto st = read_inode(ino, &node); !st) {
    return kerr_t<int64_t>(st.error());
  }
  if ((node.mode & VFS_S_IFMT) != VFS_S_IFREG) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0) {
    return int64_t{0};
  }
  size_t end = offset + len;
  if (end > DAVEFS_MAX_FILE_SIZE) {
    return kerr_t<int64_t>(KError::Nomem);
  }
  size_t done = 0;
  while (done < len) {
    size_t pos = offset + done;
    uint32_t fblk = static_cast<uint32_t>(pos / BLOCK_SIZE);
    uint32_t boff = static_cast<uint32_t>(pos % BLOCK_SIZE);
    size_t chunk = BLOCK_SIZE - boff;
    if (chunk > len - done) {
      chunk = len - done;
    }
    uint32_t phys = 0;
    if (auto st = inode_bmap(&node, fblk, true, &phys); !st) {
      return kerr_t<int64_t>(st.error());
    }
    uint8_t blk[BLOCK_SIZE];
    if (auto st = read_block(phys, blk); !st) {
      return kerr_t<int64_t>(st.error());
    }
    if (!UAccess::copyin(blk + boff, user_buf + done, chunk)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    if (auto st = write_block(phys, blk); !st) {
      return kerr_t<int64_t>(st.error());
    }
    done += chunk;
  }
  if (end > node.size) {
    node.size = static_cast<uint32_t>(end);
  }
  node.mtime_ns_lo = static_cast<uint32_t>(now_ns_lo());
  if (auto st = write_inode(ino, node); !st) {
    return kerr_t<int64_t>(st.error());
  }
  return static_cast<int64_t>(done);
}

KResult<size_t> DaveFs::write_kernel(uint32_t ino, size_t offset,
                                     const void* kbuf, size_t len) {
  if (len == 0) {
    return size_t{0};
  }
  DaveFsInode node{};
  if (auto st = read_inode(ino, &node); !st) {
    return kerr_t<size_t>(st.error());
  }
  uint32_t type = node.mode & VFS_S_IFMT;
  if (type != VFS_S_IFREG && type != VFS_S_IFLNK) {
    return kerr_t<size_t>(KError::Inval);
  }
  size_t end = offset + len;
  if (end > DAVEFS_MAX_FILE_SIZE) {
    return kerr_t<size_t>(KError::Nomem);
  }
  const auto* src = static_cast<const uint8_t*>(kbuf);
  size_t done = 0;
  while (done < len) {
    size_t pos = offset + done;
    uint32_t fblk = static_cast<uint32_t>(pos / BLOCK_SIZE);
    uint32_t boff = static_cast<uint32_t>(pos % BLOCK_SIZE);
    size_t chunk = BLOCK_SIZE - boff;
    if (chunk > len - done) {
      chunk = len - done;
    }
    uint32_t phys = 0;
    if (auto st = inode_bmap(&node, fblk, true, &phys); !st) {
      return kerr_t<size_t>(st.error());
    }
    uint8_t blk[BLOCK_SIZE];
    if (auto st = read_block(phys, blk); !st) {
      return kerr_t<size_t>(st.error());
    }
    memcpy(blk + boff, src + done, chunk);
    if (auto st = write_block(phys, blk); !st) {
      return kerr_t<size_t>(st.error());
    }
    done += chunk;
  }
  if (end > node.size) {
    node.size = static_cast<uint32_t>(end);
  }
  node.mtime_ns_lo = static_cast<uint32_t>(now_ns_lo());
  if (auto st = write_inode(ino, node); !st) {
    return kerr_t<size_t>(st.error());
  }
  return done;
}

KResult<int64_t> DaveFs::readdir(uint32_t dir_ino, size_t* offset,
                                 DaveGuestDirEntry* out) const {
  DaveFsInode dir{};
  if (auto st = read_inode(dir_ino, &dir); !st) {
    return kerr_t<int64_t>(st.error());
  }
  if ((dir.mode & VFS_S_IFMT) != VFS_S_IFDIR) {
    return kerr_t<int64_t>(KError::Inval);
  }
  size_t nents = dir.size / sizeof(DaveFsDirent);
  while (*offset < nents) {
    size_t i = (*offset)++;
    size_t off = i * sizeof(DaveFsDirent);
    uint32_t fblk = static_cast<uint32_t>(off / BLOCK_SIZE);
    uint32_t boff = static_cast<uint32_t>(off % BLOCK_SIZE);
    uint32_t phys = 0;
    DaveFsInode tmp = dir;
    if (auto st = const_cast<DaveFs*>(this)->inode_bmap(&tmp, fblk, false, &phys);
        !st) {
      continue;
    }
    uint8_t blk[BLOCK_SIZE];
    if (auto st = read_block(phys, blk); !st) {
      return kerr_t<int64_t>(st.error());
    }
    DaveFsDirent dent{};
    memcpy(&dent, blk + boff, sizeof(dent));
    if (dent.ino == 0) {
      continue;
    }
    DaveGuestDirEntry entry{};
    DaveFsInode child{};
    if (read_inode(dent.ino, &child) && child.mode != 0) {
      uint32_t t = child.mode & VFS_S_IFMT;
      if (t == VFS_S_IFDIR) {
        entry.type = VFS_DT_DIR;
      } else if (t == VFS_S_IFREG) {
        entry.type = VFS_DT_REG;
      } else if (t == VFS_S_IFCHR) {
        entry.type = VFS_DT_CHR;
      } else if (t == VFS_S_IFBLK) {
        entry.type = VFS_DT_BLK;
      } else if (t == VFS_S_IFLNK) {
        entry.type = VFS_DT_LNK;
      } else {
        entry.type = VFS_DT_UNKNOWN;
      }
    }
    size_t n = 0;
    while (n < DAVEFS_NAME_MAX && dent.name[n] != '\0') {
      n++;
    }
    if (n >= VFS_GUEST_DIR_NAME_MAX) {
      n = VFS_GUEST_DIR_NAME_MAX - 1;
    }
    if (n > 0) {
      memcpy(entry.name, dent.name, n);
    }
    entry.name[n] = '\0';
    if (out == nullptr) {
      return kerr_t<int64_t>(KError::Inval);
    }
    *out = entry;
    return int64_t{1};
  }
  return int64_t{0};
}

bool g_service_root_boot = false;

void block_fs_init() {
  /* Boot skips C++ global constructors; materialize vtables for Filesystem. */
  new (&davefs) DaveFs();
  new (&davefs_ram) DaveFs();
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
    if (davefs.mount(dev)) {
      g_root_fs = &davefs;
      g_root_fstype = "davefs";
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
    if (!preserve) {
      uint8_t blk[BLOCK_SIZE];
      if (auto st = g_block_dev->read(0, std::span<uint8_t>(blk, BLOCK_SIZE));
          !kfailed(st)) {
        DaveFsSuper probe{};
        memcpy(&probe, blk, sizeof(probe));
        preserve = (probe.magic == DAVEFS_MAGIC);
      }
    }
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
