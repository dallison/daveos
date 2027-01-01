#include "ext4.h"

#include "ext4_platform.h"

#ifndef DAVEOS_EXT4_SERVICE
#include "davefs.h"
#include "daveos_syscalls.h"
#include "landlock.h"
#include "process.h"
#include "procfs.h"
#include "sysfs.h"
#include "thread.h"
#include "uaccess.h"
#endif

#include <stdio.h>
#include <new>
#include <string.h>

using ext4_platform::now_ns;
using ext4_platform::page_size;

namespace {
class JournalScope {
 public:
  explicit JournalScope(Ext4Fs& fs) : fs_(&fs) { fs_->journal_begin(); }
  ~JournalScope() { (void)fs_->journal_commit(); }
  JournalScope(const JournalScope&) = delete;
  JournalScope& operator=(const JournalScope&) = delete;

 private:
  Ext4Fs* fs_;
};

#ifndef DAVEOS_EXT4_SERVICE
/* The block cache and scratch buffers are shared across sleeping disk I/O.
 * Before the scheduler runs there is only one thread. */
class FsLockScope {
 public:
  explicit FsLockScope(Mutex& m)
      : m_(scheduler.current != nullptr ? &m : nullptr) {
    if (m_ != nullptr) {
      m_->lock();
    }
  }
  ~FsLockScope() {
    if (m_ != nullptr) {
      m_->unlock_if_owned();
    }
  }
  FsLockScope(const FsLockScope&) = delete;
  FsLockScope& operator=(const FsLockScope&) = delete;

 private:
  Mutex* m_;
};
#endif
}  // namespace

namespace {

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

#ifndef DAVEOS_EXT4_SERVICE
uint32_t now_sec() {
  return static_cast<uint32_t>(static_cast<uint64_t>(now_ns()) / 1000000000ull);
}
#endif

bool name_is_dot(std::string_view name) {
  return name == "." || name == "..";
}

#ifdef DAVEOS_EXT4_SERVICE
bool valid_leaf(std::string_view name) {
  return !name.empty() && name.size() <= EXT4_NAME_LEN && !name_is_dot(name) &&
         name.find('/') == std::string_view::npos &&
         name.find('\0') == std::string_view::npos;
}
#endif

uint16_t dirent_min_rec(uint8_t name_len) {
  return static_cast<uint16_t>((8u + name_len + 3u) & ~3u);
}

uint64_t extent_phys(const Ext4Extent& e) {
  return (static_cast<uint64_t>(e.ee_start_hi) << 32) | e.ee_start_lo;
}

void set_extent_phys(Ext4Extent* e, uint64_t phys) {
  e->ee_start_lo = static_cast<uint32_t>(phys);
  e->ee_start_hi = static_cast<uint16_t>(phys >> 32);
}

uint64_t idx_leaf(const Ext4ExtentIdx& ix) {
  return (static_cast<uint64_t>(ix.ei_leaf_hi) << 32) | ix.ei_leaf_lo;
}

void set_idx_leaf(Ext4ExtentIdx* ix, uint64_t leaf) {
  ix->ei_leaf_lo = static_cast<uint32_t>(leaf);
  ix->ei_leaf_hi = static_cast<uint16_t>(leaf >> 32);
}

uint16_t extent_uninitialized_clear(uint16_t len) {
  /* ee_len MSB marks uninitialized; treat as allocated length. */
  return static_cast<uint16_t>(len & 0x7fffu);
}

}  // namespace

#ifdef DAVEOS_EXT4_SERVICE
/* The base vtables reference these defaults even when a daemon overrides
 * bulk I/O. block.cc and vfs.cc are kernel-only translation units. */
KStatus BlockDevice::read_sectors(uint32_t sector, uint32_t count, void* out) {
  if (!count) return kok();
  if (!out || sector >= block_count() || count > block_count() - sector)
    return kerr(KError::Inval);
  auto* dst = static_cast<uint8_t*>(out);
  for (uint32_t i = 0; i < count; ++i) {
    if (auto st = read(sector + i, {dst + i * BLOCK_SIZE, BLOCK_SIZE}); !st)
      return st;
  }
  return kok();
}

KStatus BlockDevice::write_sectors(uint32_t sector, uint32_t count, const void* in) {
  if (!count) return kok();
  if (!in || sector >= block_count() || count > block_count() - sector)
    return kerr(KError::Inval);
  const auto* src = static_cast<const uint8_t*>(in);
  for (uint32_t i = 0; i < count; ++i) {
    if (auto st = write(sector + i, {src + i * BLOCK_SIZE, BLOCK_SIZE}); !st)
      return st;
  }
  return kok();
}

KResult<size_t> Filesystem::readlink_at(FsNodeId id, std::string_view,
                                        char* buf, size_t cap) const {
  DaveWireStatus st{};
  if (auto status = inode_status(id, &st); !status) {
    return kerr_t<size_t>(status.error());
  }
  return read_kernel(id, 0, buf, st.size < cap ? st.size : cap);
}
#else
/* Strong definitions (not tentative COMMON) so BSS layout stays out of heap. */
Ext4Fs ext4fs{};
Ext4Fs ext4fs_ram{};
Filesystem* g_root_fs = nullptr;
const char* g_root_fstype = nullptr;

/* Superblock mirrors in .data (nonzero init). I/O scratch is PMM-backed. */
alignas(16) uint8_t g_daveos_ext4_sb_bytes[sizeof(Ext4SuperBlock)] = {1};
alignas(16) uint8_t g_daveos_ext4_sb_ram_bytes[sizeof(Ext4SuperBlock)] = {1};
#endif

namespace {
bool supported_super(const Ext4SuperBlock& sb, const BlockDevice& dev) {
  if (sb.s_magic != EXT4_SUPER_MAGIC || sb.s_log_block_size > 2) {
    return false;
  }
#ifdef DAVEOS_EXT4_SERVICE
  /* Only the fixed layout emitted by tools/mkext4.py. In particular both
   * bitmaps occupy exactly one block, and inode tables use whole blocks. */
  constexpr uint32_t max_bits = EXT4_DEFAULT_BLOCK_SIZE * 8;
  const uint32_t blocks = sb.s_blocks_count_lo;
  const uint32_t per_group = blocks < max_bits ? blocks : max_bits;
  const uint32_t ipg = sb.s_inodes_per_group;
  if (dev.block_size() != BLOCK_SIZE || blocks < 16 ||
      blocks > dev.block_count() / (EXT4_DEFAULT_BLOCK_SIZE / BLOCK_SIZE) ||
      sb.s_blocks_count_hi || sb.s_log_block_size != 2 ||
      sb.s_log_cluster_size != 2 || sb.s_first_data_block != 0 ||
      sb.s_blocks_per_group != per_group || sb.s_clusters_per_group != per_group ||
      sb.s_desc_size != 32 || sb.s_inode_size != EXT4_DEFAULT_INODE_SIZE ||
      ipg == 0 || ipg > max_bits || ipg % 16 != 0 ||
      sb.s_first_ino != EXT4_DEFAULT_FIRST_INO ||
      sb.s_rev_level != EXT4_DYNAMIC_REV || sb.s_state != EXT4_VALID_FS ||
      sb.s_feature_compat != EXT4_FEATURE_COMPAT_HAS_JOURNAL ||
      sb.s_feature_incompat != (EXT4_FEATURE_INCOMPAT_FILETYPE |
                                EXT4_FEATURE_INCOMPAT_EXTENTS) ||
      sb.s_feature_ro_compat != (EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER |
                                 EXT4_FEATURE_RO_COMPAT_LARGE_FILE |
                                 EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE) ||
      sb.s_journal_inum != EXT4_JOURNAL_INO || sb.s_journal_dev != 0) {
    return false;
  }
  const uint32_t groups = 1 + (blocks - 1) / per_group;
  return sb.s_inodes_count == ipg * groups &&
         sb.s_free_inodes_count <= sb.s_inodes_count &&
         sb.s_free_blocks_count_lo <= blocks && !sb.s_free_blocks_count_hi;
#else
  (void)dev;
  if ((sb.s_feature_incompat & ~EXT4_FEATURE_INCOMPAT_SUPPORTED) != 0) {
    return false;
  }
  if ((sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_EXTENTS) == 0 ||
      (sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_FILETYPE) == 0) {
    return false;
  }
  return true;
#endif
}

KStatus read_super(BlockDevice& dev, Ext4SuperBlock* sb) {
  constexpr uint32_t start = EXT4_SUPERBLOCK_OFFSET / BLOCK_SIZE;
  constexpr uint32_t count = sizeof(Ext4SuperBlock) / BLOCK_SIZE;
  if (dev.block_count() < start + count) return kerr(KError::Inval);
  if (auto st = dev.read_sectors(start, count, sb); !st) return st;
  if (!supported_super(*sb, dev)) return kerr(KError::Inval);
  return kok();
}
}  // namespace

bool Ext4Fs::probe_super(BlockDevice& dev) {
  Ext4SuperBlock sb{};
  return read_super(dev, &sb).has_value();
}

void Ext4Fs::cache_counters(uint64_t* hits, uint64_t* misses) const {
  if (hits != nullptr) {
    *hits = cache_hits_;
  }
  if (misses != nullptr) {
    *misses = cache_misses_;
  }
}

void Ext4Fs::reset_cache_counters() const {
  cache_hits_ = 0;
  cache_misses_ = 0;
}

void Ext4Fs::init_cache(size_t want_slots) {
  free_cache();
  if (want_slots > k_max_cache_slots) {
    want_slots = k_max_cache_slots;
  }
#ifdef DAVEOS_EXT4_SERVICE
  sb_ = &service_super_;
#else
  /* Superblock mirror in .data; I/O scratch on PMM (DMA-safe above _end). */
  if (this == &ext4fs_ram) {
    sb_ = reinterpret_cast<Ext4SuperBlock*>(g_daveos_ext4_sb_ram_bytes);
  } else {
    sb_ = reinterpret_cast<Ext4SuperBlock*>(g_daveos_ext4_sb_bytes);
  }
#endif
  auto s1 = ext4_platform::allocate();
  auto s2 = ext4_platform::allocate();
  if (!s1 || !s2) {
    if (s1) {
      ext4_platform::release(*s1);
    }
    if (s2) {
      ext4_platform::release(*s2);
    }
    sb_ = nullptr;
    return;
  }
  scratch_ = static_cast<uint8_t*>(*s1);
  scratch2_ = static_cast<uint8_t*>(*s2);
  cache_ = nullptr;
  cache_count_ = 0;
  cache_clock_ = 1;
  bulk_ = nullptr;
  bulk_pages_ = 0;
  if (want_slots == 0 || block_size_ > page_size) {
    return;
  }
  /* Only the index needs contiguous storage; data pages are independent.
   * Fall back to a one-page index if memory is fragmented. */
  size_t pages = (want_slots * sizeof(CacheSlot) + page_size - 1) / page_size;
  auto meta = ext4_platform::allocate(pages);
  if (!meta && pages > 1) {
    pages = 1;
    want_slots = page_size / sizeof(CacheSlot);
    meta = ext4_platform::allocate();
  }
  if (!meta) {
    return;
  }
  cache_meta_pages_ = pages;
  cache_ = static_cast<CacheSlot*>(*meta);
  size_t slots = 0;
  for (size_t i = 0; i < want_slots; i++) {
    /* A slot becomes valid only after a complete block is installed. */
    auto page = ext4_platform::allocate(1, false);
    if (!page) {
      break;
    }
    cache_[i].page = static_cast<uint8_t*>(*page);
    cache_[i].block = 0;
    cache_[i].stamp = 0;
    cache_[i].valid = false;
    slots++;
  }
  cache_count_ = slots;

  /* Bulk bounce only when the cache is live (root / hot path). */
  if (slots > 0) {
    auto bulk = ext4_platform::allocate(k_bulk_pages);
    if (bulk) {
      bulk_ = static_cast<uint8_t*>(*bulk);
      bulk_pages_ = k_bulk_pages;
    }
  }
}

void Ext4Fs::free_cache() {
  if (cache_ != nullptr) {
    for (size_t i = 0; i < cache_count_; i++) {
      if (cache_[i].page != nullptr) {
        ext4_platform::release(cache_[i].page);
        cache_[i].page = nullptr;
      }
      cache_[i].valid = false;
    }
    ext4_platform::release(cache_, cache_meta_pages_);
    cache_meta_pages_ = 0;
    cache_ = nullptr;
  }
  cache_count_ = 0;
  if (bulk_ != nullptr) {
    ext4_platform::release(bulk_, bulk_pages_);
    bulk_ = nullptr;
    bulk_pages_ = 0;
  }
  if (scratch_ != nullptr) {
    ext4_platform::release(scratch_);
    scratch_ = nullptr;
  }
  if (scratch2_ != nullptr) {
    ext4_platform::release(scratch2_);
    scratch2_ = nullptr;
  }
  sb_ = nullptr;
}

Ext4Fs::CacheSlot& Ext4Fs::cache_slot(uint32_t fs_block) const {
  /* Eight-way set associative: larger SD caches must not turn every inode
   * lookup into a scan of thousands of pages. Allow a partial last set. */
  constexpr size_t ways = 8;
  const size_t sets = (cache_count_ + ways - 1) / ways;
  const size_t first = (fs_block % sets) * ways;
  CacheSlot* victim = &cache_[first];
  for (size_t i = first; i < first + ways && i < cache_count_; ++i) {
    CacheSlot& slot = cache_[i];
    if (slot.valid && slot.block == fs_block) {
      return slot;
    }
    if (!slot.valid || (victim->valid && slot.stamp < victim->stamp)) {
      victim = &slot;
    }
  }
  return *victim;
}

Ext4Fs::CacheSlot* Ext4Fs::cache_find(uint32_t fs_block) const {
  if (cache_count_ == 0) {
    return nullptr;
  }
  CacheSlot& slot = cache_slot(fs_block);
  return slot.valid && slot.block == fs_block ? &slot : nullptr;
}

#ifdef DAVEOS_EXT4_SERVICE
/* A transaction can outlive an LRU entry (or run without an LRU). */
const uint8_t* Ext4Fs::staged_block(uint32_t block) const {
  if (txn_open_) {
    for (int i = 0; i < txn_n_; ++i)
      if (txn_[i].home == block) return txn_[i].data;
  }
  return nullptr;
}
#endif

KResult<uint8_t*> Ext4Fs::cache_get(uint32_t fs_block, ReadStats* stats) const {
  if (dev_ == nullptr || fs_block >= total_blocks_) {
    return kerr_t<uint8_t*>(KError::Inval);
  }
  if (cache_ == nullptr || cache_count_ == 0) {
    /* Uncached path: load through scratch_ (single-block callers only). */
    if (scratch_ == nullptr) {
      return kerr_t<uint8_t*>(KError::Nomem);
    }
    if (auto st = read_fs_blocks(fs_block, 1, scratch_, stats); !st) {
      return kerr_t<uint8_t*>(st.error());
    }
    return scratch_;
  }
  CacheSlot& slot = cache_slot(fs_block);
  if (!slot.valid || slot.block != fs_block) {
#ifdef DAVEOS_EXT4_SERVICE
    if (const auto* data = staged_block(fs_block)) {
      cache_put(fs_block, data);
      return slot.page;
    }
#endif
    /* A failed transfer can partially overwrite the previous block. */
    slot.valid = false;
    if (auto st = dev_->read_sectors(fs_block * sectors_per_block_,
                                    sectors_per_block_, slot.page); !st) {
      return kerr_t<uint8_t*>(st.error());
    }
    slot.block = fs_block;
    slot.valid = true;
    ++cache_misses_;
    if (stats) {
      ++stats->misses;
    }
  } else {
    ++cache_hits_;
    if (stats) {
      ++stats->hits;
    }
  }
  slot.stamp = ++cache_clock_;
  return slot.page;
}

void Ext4Fs::cache_put(uint32_t fs_block, const uint8_t* src) const {
  if (cache_ == nullptr || cache_count_ == 0 || src == nullptr ||
      fs_block >= total_blocks_) {
    return;
  }
  CacheSlot& slot = cache_slot(fs_block);
  if (slot.page != src) {
    memcpy(slot.page, src, block_size_);
  }
  slot.block = fs_block;
  slot.valid = true;
  slot.stamp = ++cache_clock_;
}

KStatus Ext4Fs::sync() {
#ifdef DAVEOS_EXT4_SERVICE
  if (io_error_ != KError::Ok) return kerr(io_error_);
#endif
  if (dev_ == nullptr) {
    return kok();
  }
  if (txn_open_) {
    txn_depth_ = 1;
    if (auto st = journal_commit(); !st) {
      return st;
    }
  }
  auto st = dev_->flush();
#ifdef DAVEOS_EXT4_SERVICE
  if (!st) io_error_ = st.error();
#endif
  return st;
}

KStatus Ext4Fs::cache_flush(uint32_t fs_block) const {
  if (cache_ == nullptr || cache_count_ == 0) {
    if (scratch_ == nullptr) {
      return kerr(KError::Nomem);
    }
    return const_cast<Ext4Fs*>(this)->write_fs_blocks(fs_block, 1, scratch_);
  }
  if (auto* slot = cache_find(fs_block)) {
    if (txn_open_ && !journal_replaying_) {
      return const_cast<Ext4Fs*>(this)->journal_log_block(fs_block, slot->page);
    }
    return const_cast<Ext4Fs*>(this)->write_fs_blocks(fs_block, 1, slot->page);
  }
  return kerr(KError::Fault);
}

void Ext4Fs::cache_invalidate(uint32_t fs_block) const {
  if (auto* slot = cache_find(fs_block)) {
    slot->valid = false;
  }
}

KStatus Ext4Fs::read_fs_blocks(uint32_t fs_block, uint32_t count,
                               void* dst, ReadStats* stats, uint8_t* bounce) const {
  if (dev_ == nullptr || dst == nullptr || count == 0) {
    return kerr(KError::Inval);
  }
  if (fs_block >= total_blocks_ || count > total_blocks_ - fs_block) {
    return kerr(KError::Inval);
  }
  /* Directory/extent scratch reads and bulk file reads share the cache.
   * Preserve multi-block transfers for each contiguous range of misses.
   * Only the bounce buffer, never an arbitrary caller buffer, is submitted
   * to the device when the caller requests staging. */
  auto* out = static_cast<uint8_t*>(dst);
  auto* io = bounce != nullptr ? bounce : out;
#ifdef DAVEOS_EXT4_SERVICE
  if (txn_open_) {
    for (uint32_t i = 0; i < count; ++i) {
      auto* block = out + i * block_size_;
      if (const auto* data = staged_block(fs_block + i)) {
        memcpy(block, data, block_size_);
      } else if (auto st = dev_->read_sectors((fs_block + i) * sectors_per_block_,
                                               sectors_per_block_, block); !st) {
        return st;
      }
    }
    return kok();
  }
#endif
  for (uint32_t i = 0; i < count;) {
    if (auto* hit = cache_find(fs_block + i)) {
      hit->stamp = ++cache_clock_;
      memcpy(out + i * block_size_, hit->page, block_size_);
      ++cache_hits_;
      if (stats) {
        ++stats->hits;
      }
      ++i;
      continue;
    }
    const uint32_t first = i++;
    if (cache_count_ == 0) {
      i = count;
    } else {
      while (i < count && cache_find(fs_block + i) == nullptr) {
        ++i;
      }
    }
    if (auto st = dev_->read_sectors((fs_block + first) * sectors_per_block_,
                                     (i - first) * sectors_per_block_,
                                     io + first * block_size_); !st) {
      return st;
    }
    cache_misses_ += i - first;
    if (stats) {
      stats->misses += i - first;
    }
    if (bounce) {
      memcpy(out + first * block_size_, io + first * block_size_,
             (i - first) * block_size_);
    }
    if (cache_count_ != 0) {
      for (uint32_t j = first; j < i; ++j) {
        cache_put(fs_block + j, io + j * block_size_);
      }
    }
  }
  return kok();
}

KStatus Ext4Fs::write_fs_blocks(uint32_t fs_block, uint32_t count,
                                const void* src) {
  if (dev_ == nullptr || src == nullptr || count == 0) {
    return kerr(KError::Inval);
  }
  if (fs_block >= total_blocks_ || count > total_blocks_ - fs_block) {
    return kerr(KError::Inval);
  }
  if (txn_open_ && !journal_replaying_) {
    const auto* in = static_cast<const uint8_t*>(src);
    for (uint32_t i = 0; i < count; i++) {
      if (auto st = journal_log_block(fs_block + i, in + i * block_size_);
          !st) {
        return st;
      }
    }
    return kok();
  }
  return write_fs_blocks_home(fs_block, count, src);
}

KStatus Ext4Fs::flush_super() {
  if (dev_ == nullptr) {
    return kerr(KError::Inval);
  }
  uint8_t buf[1024];
  memset(buf, 0, sizeof(buf));
  memcpy(buf, sb_, sizeof(*sb_));
  if (txn_open_ && !journal_replaying_ && scratch_ != nullptr) {
    uint32_t sb_block = EXT4_SUPERBLOCK_OFFSET / block_size_;
    if (auto st = read_fs_blocks(sb_block, 1, scratch_); !st) {
      return st;
    }
    memcpy(scratch_ + (EXT4_SUPERBLOCK_OFFSET % block_size_), buf, sizeof(buf));
    return journal_log_block(sb_block, scratch_);
  }
  uint32_t start = EXT4_SUPERBLOCK_OFFSET / static_cast<uint32_t>(BLOCK_SIZE);
  uint32_t nsec = 1024u / static_cast<uint32_t>(BLOCK_SIZE);
  cache_invalidate(EXT4_SUPERBLOCK_OFFSET / block_size_);
  return dev_->write_sectors(start, nsec, buf);
}

uint32_t Ext4Fs::bitmap_block(uint32_t group) const {
  if (group != 0) return group * sb_->s_blocks_per_group;
  return 1 + (num_groups_ * desc_size_ + block_size_ - 1) / block_size_;
}

bool Ext4Fs::data_blocks(uint32_t first, uint32_t count) const {
  if (!count || first >= total_blocks_ || count > total_blocks_ - first)
    return false;
  const uint32_t group = first / sb_->s_blocks_per_group;
  const uint32_t end = first + count;
  return first >= bitmap_block(group) + 2 + sb_->s_inodes_per_group / 16 &&
         end <= (group + 1) * sb_->s_blocks_per_group &&
         (!journal_base_ || end <= journal_base_ ||
          first >= journal_base_ + journal_len_);
}

bool Ext4Fs::valid_extents(const Ext4ExtentHeader* eh, bool root) const {
  const size_t cap = root ? 4 : (block_size_ - sizeof(*eh)) / sizeof(Ext4Extent);
  if (eh->eh_magic != EXT4_EXT_MAGIC || eh->eh_max != cap ||
      eh->eh_entries > cap || eh->eh_depth > (root ? 1 : 0)) {
    return false;
  }
  if (eh->eh_depth) {
    const auto* idx = reinterpret_cast<const Ext4ExtentIdx*>(eh + 1);
    for (unsigned i = 0; i < eh->eh_entries; ++i) {
      if (idx[i].ei_leaf_hi || !data_blocks(idx[i].ei_leaf_lo, 1)) return false;
    }
    return eh->eh_entries != 0;
  }
  const auto* ext = reinterpret_cast<const Ext4Extent*>(eh + 1);
  uint32_t end = 0;
  for (unsigned i = 0; i < eh->eh_entries; ++i) {
    const auto& e = ext[i];
    if (e.ee_start_hi || e.ee_len > EXT4_INIT_MAX_LEN ||
        e.ee_block < end || e.ee_block > UINT32_MAX - e.ee_len ||
        !data_blocks(e.ee_start_lo, e.ee_len)) return false;
    end = e.ee_block + e.ee_len;
  }
  return true;
}

bool Ext4Fs::valid_group(uint32_t group, const Ext4GroupDesc& gd) const {
  const uint32_t bitmap = bitmap_block(group);
  const uint32_t end = (group + 1) * sb_->s_blocks_per_group;
  const uint32_t limit = end < total_blocks_ ? end : total_blocks_;
  const uint32_t first = bitmap + 2 + sb_->s_inodes_per_group / 16;
  return gd.bg_block_bitmap_lo == bitmap && gd.bg_inode_bitmap_lo == bitmap + 1 &&
         gd.bg_inode_table_lo == bitmap + 2 && first <= limit &&
         gd.bg_free_blocks_count_lo <= limit - first &&
         gd.bg_free_inodes_count_lo <= sb_->s_inodes_per_group;
}

KStatus Ext4Fs::validate_groups() const {
  for (uint32_t g = 0; g < num_groups_; ++g) {
    Ext4GroupDesc gd{};
    if (auto st = read_group_desc(g, &gd); !st) return st;
  }
  return kok();
}

KStatus Ext4Fs::read_group_desc(uint32_t group, Ext4GroupDesc* out) const {
  if (out == nullptr || group >= num_groups_) {
    return kerr(KError::Inval);
  }
  uint32_t byte_off = group * desc_size_;
  uint32_t blk = gdt_first_block_ + (byte_off / block_size_);
  uint32_t off = byte_off % block_size_;
  auto page = cache_get(blk);
  if (!page) {
    return kerr(page.error());
  }
  memset(out, 0, sizeof(*out));
  const size_t copy = desc_size_ < sizeof(*out) ? desc_size_ : sizeof(*out);
  if (off + copy > block_size_) {
    return kerr(KError::Inval);
  }
  memcpy(out, *page + off, copy);
  if (!valid_group(group, *out)) return kerr(KError::Inval);
  return kok();
}

KStatus Ext4Fs::write_group_desc(uint32_t group, const Ext4GroupDesc& gd) {
  if (group >= num_groups_) {
    return kerr(KError::Inval);
  }
  uint32_t byte_off = group * desc_size_;
  uint32_t blk = gdt_first_block_ + (byte_off / block_size_);
  uint32_t off = byte_off % block_size_;
  auto page = cache_get(blk);
  if (!page) {
    return kerr(page.error());
  }
  if (off + desc_size_ > block_size_) {
    return kerr(KError::Inval);
  }
  memcpy(*page + off, &gd, desc_size_);
  return cache_flush(blk);
}

uint64_t Ext4Fs::inode_size_bytes(const Ext4Inode& in) {
  return (static_cast<uint64_t>(in.i_size_high) << 32) | in.i_size_lo;
}

void Ext4Fs::set_inode_size_bytes(Ext4Inode* in, uint64_t sz) {
  in->i_size_lo = static_cast<uint32_t>(sz);
  in->i_size_high = static_cast<uint32_t>(sz >> 32);
}

int64_t Ext4Fs::decode_time_ns(uint32_t sec, uint32_t extra) {
  uint32_t nsec = extra >> 2;
  if (nsec >= 1000000000u) {
    nsec = 0;
  }
  return static_cast<int64_t>(sec) * 1000000000LL +
         static_cast<int64_t>(nsec);
}

void Ext4Fs::encode_time_ns(int64_t ns, uint32_t* sec_out, uint32_t* extra_out) {
  if (ns < 0) {
    ns = 0;
  }
  uint64_t uns = static_cast<uint64_t>(ns);
  uint32_t sec = static_cast<uint32_t>(uns / 1000000000ull);
  uint32_t nsec = static_cast<uint32_t>(uns % 1000000000ull);
  *sec_out = sec;
  *extra_out = (nsec << 2);
}

void Ext4Fs::init_empty_extents(Ext4Inode* in) {
  memset(in->i_block, 0, sizeof(in->i_block));
  auto* eh = reinterpret_cast<Ext4ExtentHeader*>(in->i_block);
  eh->eh_magic = EXT4_EXT_MAGIC;
  eh->eh_entries = 0;
  eh->eh_max = 4;
  eh->eh_depth = 0;
  eh->eh_generation = 0;
  in->i_flags |= EXT4_EXTENTS_FL;
}

KStatus Ext4Fs::read_inode(uint32_t ino, Ext4Inode* out) const {
#ifdef DAVEOS_EXT4_SERVICE
  if (io_error_ != KError::Ok) return kerr(io_error_);
#endif
  /* Reserved inodes other than root and the journal are never valid. The
   * journal inode must stay readable after journal_ is set: the kernel
   * journal_map re-reads it on every access. */
  if (ino < EXT4_DEFAULT_FIRST_INO && ino != EXT4_ROOT_INO &&
      ino != EXT4_JOURNAL_INO) return kerr(KError::Inval);
  if (sb_ == nullptr || out == nullptr || ino == 0 || ino > sb_->s_inodes_count) {
    return kerr(KError::Inval);
  }
  uint32_t group = (ino - 1) / sb_->s_inodes_per_group;
  uint32_t index = (ino - 1) % sb_->s_inodes_per_group;
  Ext4GroupDesc gd{};
  if (auto st = read_group_desc(group, &gd); !st) {
    return st;
  }
  uint64_t table = gd.bg_inode_table_lo;
  if (desc_size_ >= 64) {
    table |= static_cast<uint64_t>(gd.bg_inode_table_hi) << 32;
  }
  uint32_t byte_off = index * inode_size_;
  uint32_t blk = static_cast<uint32_t>(table + (byte_off / block_size_));
  uint32_t off = byte_off % block_size_;
  auto page = cache_get(blk);
  if (!page) {
    return kerr(page.error());
  }
  memset(out, 0, sizeof(*out));
  size_t copy = inode_size_ < sizeof(*out) ? inode_size_ : sizeof(*out);
  memcpy(out, *page + off, copy);
  {
    const uint32_t type = out->i_mode & VFS_S_IFMT;
  if (out->i_size_high || (out->i_flags & ~EXT4_EXTENTS_FL) ||
      (type == VFS_S_IFDIR && (!out->i_size_lo || out->i_size_lo % block_size_ ||
                               out->i_size_lo / block_size_ > total_blocks_))) {
    return kerr(KError::Inval);
  }
  /* mkext4 leaves EXTENTS_FL set on device nodes with an inline rdev. */
  if (type == VFS_S_IFCHR || type == VFS_S_IFBLK) return kok();
  if (out->i_flags & EXT4_EXTENTS_FL) {
    const auto* eh = reinterpret_cast<const Ext4ExtentHeader*>(out->i_block);
    if (!valid_extents(eh, true) || (type == VFS_S_IFDIR && !eh->eh_entries))
      return kerr(KError::Inval);
  } else if (type == VFS_S_IFREG || type == VFS_S_IFDIR ||
             (type == VFS_S_IFLNK && (out->i_blocks_lo ||
                                      out->i_size_lo > sizeof(out->i_block)))) {
    return kerr(KError::Inval);
  }
  }
  return kok();
}

KStatus Ext4Fs::write_inode(uint32_t ino, const Ext4Inode& in) {
  if (ino == 0 || ino > sb_->s_inodes_count) {
    return kerr(KError::Inval);
  }
  uint32_t group = (ino - 1) / sb_->s_inodes_per_group;
  uint32_t index = (ino - 1) % sb_->s_inodes_per_group;
  Ext4GroupDesc gd{};
  if (auto st = read_group_desc(group, &gd); !st) {
    return st;
  }
  uint64_t table = gd.bg_inode_table_lo;
  if (desc_size_ >= 64) {
    table |= static_cast<uint64_t>(gd.bg_inode_table_hi) << 32;
  }
  uint32_t byte_off = index * inode_size_;
  uint32_t blk = static_cast<uint32_t>(table + (byte_off / block_size_));
  uint32_t off = byte_off % block_size_;
  auto page = cache_get(blk);
  if (!page) {
    return kerr(page.error());
  }
  size_t copy = inode_size_ < sizeof(in) ? inode_size_ : sizeof(in);
  memcpy(*page + off, &in, copy);
  return cache_flush(blk);
}

KResult<uint32_t> Ext4Fs::alloc_block(uint32_t goal_group) {
  if (sb_->s_free_blocks_count_lo == 0) {
    return kerr_t<uint32_t>(KError::Nomem);
  }
  uint32_t start_g = goal_group < num_groups_ ? goal_group : 0;
  if (block_alloc_hint_ != 0) {
    start_g = (block_alloc_hint_ - sb_->s_first_data_block) / sb_->s_blocks_per_group;
    if (start_g >= num_groups_) {
      start_g = 0;
    }
  }
  for (uint32_t gi = 0; gi < num_groups_; gi++) {
    uint32_t g = (start_g + gi) % num_groups_;
    Ext4GroupDesc gd{};
    if (auto st = read_group_desc(g, &gd); !st) {
      return kerr_t<uint32_t>(st.error());
    }
    uint32_t free_lo = gd.bg_free_blocks_count_lo;
    if (desc_size_ >= 64) {
      free_lo |= static_cast<uint32_t>(gd.bg_free_blocks_count_hi) << 16;
    }
    if (free_lo == 0) {
      continue;
    }
    uint64_t bmap = gd.bg_block_bitmap_lo;
    if (desc_size_ >= 64) {
      bmap |= static_cast<uint64_t>(gd.bg_block_bitmap_hi) << 32;
    }
    auto page = cache_get(static_cast<uint32_t>(bmap));
    if (!page) {
      return kerr_t<uint32_t>(page.error());
    }
    uint32_t group_first =
        sb_->s_first_data_block + g * sb_->s_blocks_per_group;
    uint32_t group_count = sb_->s_blocks_per_group;
    if (group_first >= total_blocks_) {
      continue;
    }
    if (group_first + group_count > total_blocks_) {
      group_count = total_blocks_ - group_first;
    }
    uint32_t hint_off = 0;
    if (block_alloc_hint_ >= group_first &&
        block_alloc_hint_ < group_first + group_count) {
      hint_off = block_alloc_hint_ - group_first;
    }
    for (uint32_t bi = 0; bi < group_count; bi++) {
      uint32_t bit = (hint_off + bi) % group_count;
      uint32_t byte = bit / 8;
      uint8_t mask = static_cast<uint8_t>(1u << (bit % 8));
      if (((*page)[byte] & mask) != 0) {
        continue;
      }
      if (!data_blocks(group_first + bit, 1))
        return kerr_t<uint32_t>(KError::Inval);
      (*page)[byte] = static_cast<uint8_t>((*page)[byte] | mask);
      if (auto st = cache_flush(static_cast<uint32_t>(bmap)); !st) {
        return kerr_t<uint32_t>(st.error());
      }
      free_lo--;
      gd.bg_free_blocks_count_lo = static_cast<uint16_t>(free_lo);
      if (desc_size_ >= 64) {
        gd.bg_free_blocks_count_hi = static_cast<uint16_t>(free_lo >> 16);
      }
      if (auto st = write_group_desc(g, gd); !st) {
        return kerr_t<uint32_t>(st.error());
      }
      sb_->s_free_blocks_count_lo--;
      if (auto st = flush_super(); !st) {
        return kerr_t<uint32_t>(st.error());
      }
      uint32_t blk = group_first + bit;
      block_alloc_hint_ = blk + 1;
      /* Both scratch buffers are mandatory at mount/format. */
      memset(scratch2_, 0, block_size_);
      if (auto st = write_fs_blocks(blk, 1, scratch2_); !st) {
        return kerr_t<uint32_t>(st.error());
      }
      return blk;
    }
  }
  return kerr_t<uint32_t>(KError::Nomem);
}

KStatus Ext4Fs::free_block(uint32_t fs_block) {
  if (fs_block < sb_->s_first_data_block || fs_block >= total_blocks_) {
    return kerr(KError::Inval);
  }
  uint32_t g = (fs_block - sb_->s_first_data_block) / sb_->s_blocks_per_group;
  uint32_t bit = (fs_block - sb_->s_first_data_block) % sb_->s_blocks_per_group;
  Ext4GroupDesc gd{};
  if (auto st = read_group_desc(g, &gd); !st) {
    return st;
  }
  uint64_t bmap = gd.bg_block_bitmap_lo;
  if (desc_size_ >= 64) {
    bmap |= static_cast<uint64_t>(gd.bg_block_bitmap_hi) << 32;
  }
  auto page = cache_get(static_cast<uint32_t>(bmap));
  if (!page) {
    return kerr(page.error());
  }
  uint32_t byte = bit / 8;
  uint8_t mask = static_cast<uint8_t>(1u << (bit % 8));
  if (((*page)[byte] & mask) == 0) {
    return kok(); /* already free */
  }
  (*page)[byte] = static_cast<uint8_t>((*page)[byte] & static_cast<uint8_t>(~mask));
  if (auto st = cache_flush(static_cast<uint32_t>(bmap)); !st) {
    return st;
  }
  uint32_t free_lo = gd.bg_free_blocks_count_lo;
  if (desc_size_ >= 64) {
    free_lo |= static_cast<uint32_t>(gd.bg_free_blocks_count_hi) << 16;
  }
  free_lo++;
  gd.bg_free_blocks_count_lo = static_cast<uint16_t>(free_lo);
  if (desc_size_ >= 64) {
    gd.bg_free_blocks_count_hi = static_cast<uint16_t>(free_lo >> 16);
  }
  if (auto st = write_group_desc(g, gd); !st) {
    return st;
  }
  sb_->s_free_blocks_count_lo++;
  return flush_super();
}

KResult<uint32_t> Ext4Fs::alloc_inode(uint32_t pref_group, bool is_dir) {
  if (sb_->s_free_inodes_count == 0) {
    return kerr_t<uint32_t>(KError::Nomem);
  }
  uint32_t start_g = pref_group < num_groups_ ? pref_group : 0;
  for (uint32_t gi = 0; gi < num_groups_; gi++) {
    uint32_t g = (start_g + gi) % num_groups_;
    Ext4GroupDesc gd{};
    if (auto st = read_group_desc(g, &gd); !st) {
      return kerr_t<uint32_t>(st.error());
    }
    uint32_t free_i = gd.bg_free_inodes_count_lo;
    if (desc_size_ >= 64) {
      free_i |= static_cast<uint32_t>(gd.bg_free_inodes_count_hi) << 16;
    }
    if (free_i == 0) {
      continue;
    }
    uint64_t imap = gd.bg_inode_bitmap_lo;
    if (desc_size_ >= 64) {
      imap |= static_cast<uint64_t>(gd.bg_inode_bitmap_hi) << 32;
    }
    auto page = cache_get(static_cast<uint32_t>(imap));
    if (!page) {
      return kerr_t<uint32_t>(page.error());
    }
    uint32_t first_ino = g * sb_->s_inodes_per_group + 1;
    for (uint32_t bit = 0; bit < sb_->s_inodes_per_group; bit++) {
      uint32_t ino = first_ino + bit;
      if (ino > sb_->s_inodes_count) {
        break;
      }
      if (g == 0 && ino < sb_->s_first_ino) {
        continue; /* reserved; already marked used */
      }
      uint32_t byte = bit / 8;
      uint8_t mask = static_cast<uint8_t>(1u << (bit % 8));
      if (((*page)[byte] & mask) != 0) {
        continue;
      }
      (*page)[byte] = static_cast<uint8_t>((*page)[byte] | mask);
      if (auto st = cache_flush(static_cast<uint32_t>(imap)); !st) {
        return kerr_t<uint32_t>(st.error());
      }
      free_i--;
      gd.bg_free_inodes_count_lo = static_cast<uint16_t>(free_i);
      if (desc_size_ >= 64) {
        gd.bg_free_inodes_count_hi = static_cast<uint16_t>(free_i >> 16);
      }
      if (is_dir) {
        uint32_t dirs = gd.bg_used_dirs_count_lo;
        if (desc_size_ >= 64) {
          dirs |= static_cast<uint32_t>(gd.bg_used_dirs_count_hi) << 16;
        }
        dirs++;
        gd.bg_used_dirs_count_lo = static_cast<uint16_t>(dirs);
        if (desc_size_ >= 64) {
          gd.bg_used_dirs_count_hi = static_cast<uint16_t>(dirs >> 16);
        }
      }
      if (auto st = write_group_desc(g, gd); !st) {
        return kerr_t<uint32_t>(st.error());
      }
      sb_->s_free_inodes_count--;
      if (auto st = flush_super(); !st) {
        return kerr_t<uint32_t>(st.error());
      }
      Ext4Inode empty{};
      memset(&empty, 0, sizeof(empty));
      if (auto st = write_inode(ino, empty); !st) {
        return kerr_t<uint32_t>(st.error());
      }
      return ino;
    }
  }
  return kerr_t<uint32_t>(KError::Nomem);
}

KStatus Ext4Fs::free_inode(uint32_t ino, bool was_dir) {
  if (ino == 0 || ino > sb_->s_inodes_count) {
    return kerr(KError::Inval);
  }
  uint32_t g = (ino - 1) / sb_->s_inodes_per_group;
  uint32_t bit = (ino - 1) % sb_->s_inodes_per_group;
  Ext4GroupDesc gd{};
  if (auto st = read_group_desc(g, &gd); !st) {
    return st;
  }
  uint64_t imap = gd.bg_inode_bitmap_lo;
  if (desc_size_ >= 64) {
    imap |= static_cast<uint64_t>(gd.bg_inode_bitmap_hi) << 32;
  }
  auto page = cache_get(static_cast<uint32_t>(imap));
  if (!page) {
    return kerr(page.error());
  }
  uint32_t byte = bit / 8;
  uint8_t mask = static_cast<uint8_t>(1u << (bit % 8));
  if (((*page)[byte] & mask) == 0) {
    return kok();
  }
#ifndef DAVEOS_EXT4_SERVICE
  Landlock::retire(this, ino);
#endif
  (*page)[byte] = static_cast<uint8_t>((*page)[byte] & static_cast<uint8_t>(~mask));
  if (auto st = cache_flush(static_cast<uint32_t>(imap)); !st) {
    return st;
  }
  uint32_t free_i = gd.bg_free_inodes_count_lo;
  if (desc_size_ >= 64) {
    free_i |= static_cast<uint32_t>(gd.bg_free_inodes_count_hi) << 16;
  }
  free_i++;
  gd.bg_free_inodes_count_lo = static_cast<uint16_t>(free_i);
  if (desc_size_ >= 64) {
    gd.bg_free_inodes_count_hi = static_cast<uint16_t>(free_i >> 16);
  }
  if (was_dir) {
    uint32_t dirs = gd.bg_used_dirs_count_lo;
    if (desc_size_ >= 64) {
      dirs |= static_cast<uint32_t>(gd.bg_used_dirs_count_hi) << 16;
    }
    if (dirs > 0) {
      dirs--;
    }
    gd.bg_used_dirs_count_lo = static_cast<uint16_t>(dirs);
    if (desc_size_ >= 64) {
      gd.bg_used_dirs_count_hi = static_cast<uint16_t>(dirs >> 16);
    }
  }
  if (auto st = write_group_desc(g, gd); !st) {
    return st;
  }
  sb_->s_free_inodes_count++;
  Ext4Inode empty{};
  memset(&empty, 0, sizeof(empty));
  if (auto st = write_inode(ino, empty); !st) {
    return st;
  }
  return flush_super();
}

KStatus Ext4Fs::extent_lookup(const Ext4Inode& in, uint32_t lblock,
                              uint32_t max_blocks, ExtentRun* out) const {
  if (out == nullptr) {
    return kerr(KError::Inval);
  }
  out->phys_block = 0;
  out->count = max_blocks == 0 ? 1 : max_blocks;
  if ((in.i_flags & EXT4_EXTENTS_FL) == 0) {
    return kok(); /* hole / non-extent */
  }
  const Ext4ExtentHeader* eh =
      reinterpret_cast<const Ext4ExtentHeader*>(in.i_block);
  if (eh->eh_magic != EXT4_EXT_MAGIC) {
    return kerr(KError::Inval);
  }
  /* leaf in scratch2_ */
  const Ext4ExtentHeader* leaf = eh;
  uint16_t depth = eh->eh_depth;
  while (depth > 0) {
    if (leaf->eh_entries == 0) {
      return kok();
    }
    const auto* idx = reinterpret_cast<const Ext4ExtentIdx*>(leaf + 1);
    uint16_t best = 0;
    for (uint16_t i = 1; i < leaf->eh_entries; i++) {
      if (idx[i].ei_block <= lblock && idx[i].ei_block >= idx[best].ei_block) {
        best = i;
      }
    }
    if (idx[best].ei_block > lblock) {
      return kok();
    }
    uint64_t leaf_blk = idx_leaf(idx[best]);
    if (leaf_blk == 0 || leaf_blk >= total_blocks_) {
      return kerr(KError::Inval);
    }
    if (auto st = read_fs_blocks(static_cast<uint32_t>(leaf_blk), 1, scratch2_);
        !st) {
      return st;
    }
    leaf = reinterpret_cast<const Ext4ExtentHeader*>(scratch2_);
    if (!valid_extents(leaf, false)) return kerr(KError::Inval);
    if (leaf->eh_magic != EXT4_EXT_MAGIC) {
      return kerr(KError::Inval);
    }
    depth--;
  }
  if (leaf->eh_entries == 0) {
    return kok();
  }
  const auto* ext = reinterpret_cast<const Ext4Extent*>(leaf + 1);
  for (uint16_t i = 0; i < leaf->eh_entries; i++) {
    uint16_t elen = extent_uninitialized_clear(ext[i].ee_len);
    if (elen == 0) {
      continue;
    }
    uint32_t start = ext[i].ee_block;
    uint32_t end = start + elen;
    if (lblock < start) {
      uint32_t hole = start - lblock;
      out->phys_block = 0;
      out->count = hole < max_blocks ? hole : max_blocks;
      if (out->count == 0) {
        out->count = 1;
      }
      return kok();
    }
    if (lblock < end) {
      uint32_t off = lblock - start;
      out->phys_block = static_cast<uint32_t>(extent_phys(ext[i]) + off);
      out->count = elen - off;
      if (out->count > max_blocks) {
        out->count = max_blocks;
      }
      if (out->count == 0) {
        out->count = 1;
      }
      return kok();
    }
  }
  return kok();
}

namespace {

KStatus insert_extent_leaf(Ext4ExtentHeader* eh, uint32_t lblock, uint32_t pblock,
                           uint16_t max_entries) {
  if (eh->eh_magic != EXT4_EXT_MAGIC || eh->eh_depth != 0) {
    return kerr(KError::Inval);
  }
  auto* ext = reinterpret_cast<Ext4Extent*>(eh + 1);
  /* Try to extend previous contiguous extent. */
  if (eh->eh_entries > 0) {
    Ext4Extent& last = ext[eh->eh_entries - 1];
    uint16_t elen = extent_uninitialized_clear(last.ee_len);
    if (last.ee_block + elen == lblock &&
        extent_phys(last) + elen == pblock && elen < EXT4_INIT_MAX_LEN) {
      last.ee_len = static_cast<uint16_t>(elen + 1);
      return kok();
    }
  }
  if (eh->eh_entries >= max_entries || eh->eh_entries >= eh->eh_max) {
    return kerr(KError::Nomem);
  }
  /* Insert sorted by ee_block. */
  uint16_t pos = eh->eh_entries;
  for (uint16_t i = 0; i < eh->eh_entries; i++) {
    if (ext[i].ee_block > lblock) {
      pos = i;
      break;
    }
    uint16_t elen = extent_uninitialized_clear(ext[i].ee_len);
    if (ext[i].ee_block <= lblock && lblock < ext[i].ee_block + elen) {
      return kerr(KError::Inval); /* overlap */
    }
  }
  for (uint16_t i = eh->eh_entries; i > pos; i--) {
    ext[i] = ext[i - 1];
  }
  ext[pos].ee_block = lblock;
  ext[pos].ee_len = 1;
  set_extent_phys(&ext[pos], pblock);
  eh->eh_entries++;
  return kok();
}

}  // namespace

KResult<uint32_t> Ext4Fs::extent_get_or_alloc(Ext4Inode* in, uint32_t ino,
                                              uint32_t lblock) {
  (void)ino;
  if (in == nullptr) {
    return kerr_t<uint32_t>(KError::Inval);
  }
  if ((in->i_flags & EXT4_EXTENTS_FL) == 0) {
    init_empty_extents(in);
  }
  ExtentRun run{};
  if (auto st = extent_lookup(*in, lblock, 1, &run); !st) {
    return kerr_t<uint32_t>(st.error());
  }
  if (run.phys_block != 0) {
    return run.phys_block;
  }

  uint32_t goal_group = 0;
  auto* eh = reinterpret_cast<Ext4ExtentHeader*>(in->i_block);
  if (eh->eh_depth == 0 && eh->eh_entries > 0) {
    auto* ext = reinterpret_cast<Ext4Extent*>(eh + 1);
    Ext4Extent& last = ext[eh->eh_entries - 1];
    uint16_t elen = extent_uninitialized_clear(last.ee_len);
    uint64_t next = extent_phys(last) + elen;
    if (last.ee_block + elen == lblock && next < total_blocks_ &&
        elen < EXT4_INIT_MAX_LEN) {
      /* Prefer contiguous physical block. */
      block_alloc_hint_ = static_cast<uint32_t>(next);
    }
    goal_group =
        (static_cast<uint32_t>(extent_phys(last)) - sb_->s_first_data_block) /
        sb_->s_blocks_per_group;
  }
  auto pb = alloc_block(goal_group);
  if (!pb) {
    return kerr_t<uint32_t>(pb.error());
  }

  if (eh->eh_depth == 0) {
    auto st = insert_extent_leaf(eh, lblock, *pb, 4);
    if (st) {
      in->i_blocks_lo += sectors_per_block_;
      return *pb;
    }
    if (st.error() != KError::Nomem) {
      (void)free_block(*pb);
      return kerr_t<uint32_t>(st.error());
    }
    /* Promote depth 0 -> 1: move 4 extents into a new leaf block. */
    auto leaf_blk = alloc_block(goal_group);
    if (!leaf_blk) {
      (void)free_block(*pb);
      return kerr_t<uint32_t>(leaf_blk.error());
    }
    memset(scratch2_, 0, block_size_);
    auto* leaf_eh = reinterpret_cast<Ext4ExtentHeader*>(scratch2_);
    leaf_eh->eh_magic = EXT4_EXT_MAGIC;
    leaf_eh->eh_entries = eh->eh_entries;
    leaf_eh->eh_max =
        static_cast<uint16_t>((block_size_ - sizeof(Ext4ExtentHeader)) / 12);
    leaf_eh->eh_depth = 0;
    leaf_eh->eh_generation = 0;
    memcpy(leaf_eh + 1, eh + 1, eh->eh_entries * sizeof(Ext4Extent));
    if (auto ist = insert_extent_leaf(leaf_eh, lblock, *pb, leaf_eh->eh_max);
        !ist) {
      (void)free_block(*pb);
      (void)free_block(*leaf_blk);
      return kerr_t<uint32_t>(ist.error());
    }
    if (auto wst = write_fs_blocks(*leaf_blk, 1, scratch2_); !wst) {
      (void)free_block(*pb);
      (void)free_block(*leaf_blk);
      return kerr_t<uint32_t>(wst.error());
    }
    uint32_t first_logical = reinterpret_cast<Ext4Extent*>(eh + 1)->ee_block;
    memset(in->i_block, 0, sizeof(in->i_block));
    eh = reinterpret_cast<Ext4ExtentHeader*>(in->i_block);
    eh->eh_magic = EXT4_EXT_MAGIC;
    eh->eh_entries = 1;
    eh->eh_max = 4;
    eh->eh_depth = 1;
    eh->eh_generation = 0;
    auto* ix = reinterpret_cast<Ext4ExtentIdx*>(eh + 1);
    ix->ei_block = first_logical;
    set_idx_leaf(ix, *leaf_blk);
    in->i_blocks_lo += sectors_per_block_ * 2; /* data + leaf meta */
    return *pb;
  }

  /* Depth >= 1: walk to leaf and insert (support depth 1 primarily). */
  Ext4ExtentHeader* root = eh;
  if (root->eh_entries == 0) {
    auto leaf_blk = alloc_block(goal_group);
    if (!leaf_blk) {
      (void)free_block(*pb);
      return kerr_t<uint32_t>(leaf_blk.error());
    }
    memset(scratch2_, 0, block_size_);
    auto* leaf_eh = reinterpret_cast<Ext4ExtentHeader*>(scratch2_);
    leaf_eh->eh_magic = EXT4_EXT_MAGIC;
    leaf_eh->eh_entries = 0;
    leaf_eh->eh_max =
        static_cast<uint16_t>((block_size_ - sizeof(Ext4ExtentHeader)) / 12);
    leaf_eh->eh_depth = 0;
    if (auto ist = insert_extent_leaf(leaf_eh, lblock, *pb, leaf_eh->eh_max);
        !ist) {
      (void)free_block(*pb);
      (void)free_block(*leaf_blk);
      return kerr_t<uint32_t>(ist.error());
    }
    if (auto wst = write_fs_blocks(*leaf_blk, 1, scratch2_); !wst) {
      (void)free_block(*pb);
      (void)free_block(*leaf_blk);
      return kerr_t<uint32_t>(wst.error());
    }
    auto* ix = reinterpret_cast<Ext4ExtentIdx*>(root + 1);
    ix->ei_block = lblock;
    set_idx_leaf(ix, *leaf_blk);
    root->eh_entries = 1;
    in->i_blocks_lo += sectors_per_block_ * 2;
    return *pb;
  }
  auto* idx = reinterpret_cast<Ext4ExtentIdx*>(root + 1);
  uint16_t best = 0;
  for (uint16_t i = 1; i < root->eh_entries; i++) {
    if (idx[i].ei_block <= lblock && idx[i].ei_block >= idx[best].ei_block) {
      best = i;
    }
  }
  uint32_t leaf_blk = static_cast<uint32_t>(idx_leaf(idx[best]));
  if (auto st = read_fs_blocks(leaf_blk, 1, scratch2_); !st) {
    (void)free_block(*pb);
    return kerr_t<uint32_t>(st.error());
  }
  auto* leaf_eh = reinterpret_cast<Ext4ExtentHeader*>(scratch2_);
  if (!valid_extents(leaf_eh, false)) {
    (void)free_block(*pb);
    return kerr_t<uint32_t>(KError::Inval);
  }
  auto ist = insert_extent_leaf(leaf_eh, lblock, *pb, leaf_eh->eh_max);
  if (!ist) {
    if (ist.error() != KError::Nomem || root->eh_entries >= root->eh_max) {
      (void)free_block(*pb);
      return kerr_t<uint32_t>(ist.error());
    }
    /* Allocate a new leaf and index entry. */
    auto new_leaf = alloc_block(goal_group);
    if (!new_leaf) {
      (void)free_block(*pb);
      return kerr_t<uint32_t>(new_leaf.error());
    }
    memset(scratch2_, 0, block_size_);
    auto* nleh = reinterpret_cast<Ext4ExtentHeader*>(scratch2_);
    nleh->eh_magic = EXT4_EXT_MAGIC;
    nleh->eh_entries = 0;
    nleh->eh_max =
        static_cast<uint16_t>((block_size_ - sizeof(Ext4ExtentHeader)) / 12);
    nleh->eh_depth = 0;
    if (auto nist = insert_extent_leaf(nleh, lblock, *pb, nleh->eh_max); !nist) {
      (void)free_block(*pb);
      (void)free_block(*new_leaf);
      return kerr_t<uint32_t>(nist.error());
    }
    if (auto wst = write_fs_blocks(*new_leaf, 1, scratch2_); !wst) {
      (void)free_block(*pb);
      (void)free_block(*new_leaf);
      return kerr_t<uint32_t>(wst.error());
    }
    idx[root->eh_entries].ei_block = lblock;
    set_idx_leaf(&idx[root->eh_entries], *new_leaf);
    root->eh_entries++;
    in->i_blocks_lo += sectors_per_block_ * 2;
    return *pb;
  }
  if (auto wst = write_fs_blocks(leaf_blk, 1, scratch2_); !wst) {
    (void)free_block(*pb);
    return kerr_t<uint32_t>(wst.error());
  }
  in->i_blocks_lo += sectors_per_block_;
  return *pb;
}

KStatus Ext4Fs::extent_truncate_from(Ext4Inode* in, uint32_t first_lblock) {
  if (in == nullptr) {
    return kerr(KError::Inval);
  }
  if ((in->i_flags & EXT4_EXTENTS_FL) == 0) {
    return kok();
  }
  auto* eh = reinterpret_cast<Ext4ExtentHeader*>(in->i_block);
  if (eh->eh_magic != EXT4_EXT_MAGIC) {
    return kerr(KError::Inval);
  }

  // Only the daemon can abort the entire transaction. The kernel must
  // finish removing references to blocks it has already freed.
  auto release = [&](uint32_t block) -> KStatus {
#ifdef DAVEOS_EXT4_SERVICE
    return free_block(block);
#else
    (void)free_block(block);
    return kok();
#endif
  };
  auto free_leaf_from = [&](Ext4ExtentHeader* leaf) -> KStatus {
    auto* ext = reinterpret_cast<Ext4Extent*>(leaf + 1);
    uint16_t write = 0;
    for (uint16_t i = 0; i < leaf->eh_entries; i++) {
      uint16_t elen = extent_uninitialized_clear(ext[i].ee_len);
      uint32_t start = ext[i].ee_block;
      uint32_t end = start + elen;
      if (end <= first_lblock) {
        ext[write++] = ext[i];
        continue;
      }
      if (start >= first_lblock) {
        for (uint16_t b = 0; b < elen; b++) {
          if (auto st = release(static_cast<uint32_t>(extent_phys(ext[i]) + b)); !st)
            return st;
          if (in->i_blocks_lo >= sectors_per_block_) {
            in->i_blocks_lo -= sectors_per_block_;
          }
        }
        continue;
      }
      /* Partial: keep [start, first_lblock). */
      uint16_t keep = static_cast<uint16_t>(first_lblock - start);
      for (uint16_t b = keep; b < elen; b++) {
        if (auto st = release(static_cast<uint32_t>(extent_phys(ext[i]) + b)); !st)
          return st;
        if (in->i_blocks_lo >= sectors_per_block_) {
          in->i_blocks_lo -= sectors_per_block_;
        }
      }
      ext[i].ee_len = keep;
      ext[write++] = ext[i];
    }
    leaf->eh_entries = write;
    return kok();
  };

  if (eh->eh_depth == 0) {
    return free_leaf_from(eh);
  }

  /* Depth 1: truncate each leaf, free empty leaves. */
  auto* idx = reinterpret_cast<Ext4ExtentIdx*>(eh + 1);
  uint16_t write = 0;
  for (uint16_t i = 0; i < eh->eh_entries; i++) {
    uint32_t leaf_blk = static_cast<uint32_t>(idx_leaf(idx[i]));
    if (auto st = read_fs_blocks(leaf_blk, 1, scratch2_); !st) {
      return st;
    }
    auto* leaf = reinterpret_cast<Ext4ExtentHeader*>(scratch2_);
    if (!valid_extents(leaf, false)) return kerr(KError::Inval);
    if (auto st = free_leaf_from(leaf); !st) {
      return st;
    }
    if (leaf->eh_entries == 0) {
      if (auto st = release(leaf_blk); !st) return st;
      if (in->i_blocks_lo >= sectors_per_block_) {
        in->i_blocks_lo -= sectors_per_block_;
      }
      continue;
    }
    if (auto st = write_fs_blocks(leaf_blk, 1, scratch2_); !st) {
      return st;
    }
    auto* next = reinterpret_cast<Ext4Extent*>(leaf + 1);
    idx[write] = idx[i];
    idx[write].ei_block = next->ee_block;
    write++;
  }
  eh->eh_entries = write;
  if (write == 0) {
    /* Collapse back to empty depth-0 root. */
    init_empty_extents(in);
  }
  return kok();
}

uint8_t Ext4Fs::mode_to_ftype(uint32_t mode) {
  switch (mode & VFS_S_IFMT) {
    case VFS_S_IFREG:
      return EXT4_FT_REG_FILE;
    case VFS_S_IFDIR:
      return EXT4_FT_DIR;
    case VFS_S_IFCHR:
      return EXT4_FT_CHRDEV;
    case VFS_S_IFBLK:
      return EXT4_FT_BLKDEV;
    case VFS_S_IFIFO:
      return EXT4_FT_FIFO;
    case VFS_S_IFSOCK:
      return EXT4_FT_SOCK;
    case VFS_S_IFLNK:
      return EXT4_FT_SYMLINK;
    default:
      return EXT4_FT_UNKNOWN;
  }
}

// Store kernel IDs, not the caller's namespace-relative view. Initialize
// ownership before publishing the directory entry, including for mode 0700.
void Ext4Fs::init_owner(Ext4Inode& inode) const {
#ifdef DAVEOS_EXT4_SERVICE
  const uint32_t uid = caller_uid_;
  const uint32_t gid = caller_gid_;
#else
  const Process* p = Process::current;
  if (!p) return;
  const uint32_t uid = p->euid();
  const uint32_t gid = p->egid();
#endif
  inode.i_uid = static_cast<uint16_t>(uid);
  inode.i_uid_high = static_cast<uint16_t>(uid >> 16);
  inode.i_gid = static_cast<uint16_t>(gid);
  inode.i_gid_high = static_cast<uint16_t>(gid >> 16);
}

namespace {
uint32_t inode_uid(const Ext4Inode& inode) {
  return inode.i_uid | (static_cast<uint32_t>(inode.i_uid_high) << 16);
}

uint32_t inode_gid(const Ext4Inode& inode) {
  return inode.i_gid | (static_cast<uint32_t>(inode.i_gid_high) << 16);
}
}  // namespace

bool Ext4Fs::directory_access(const Ext4Inode& dir, unsigned bit) const {
#ifdef DAVEOS_EXT4_SERVICE
  if (!caller_uid_) return true;
  if (caller_uid_ == inode_uid(dir)) return dir.i_mode & (bit << 6);
  bool member = caller_gid_ == inode_gid(dir);
#else
  const Process* p = Process::current;
  if (!p || !p->euid()) return true;
  if (p->euid() == inode_uid(dir)) return dir.i_mode & (bit << 6);
  const uint32_t gid = inode_gid(dir);
  bool member = p->egid() == gid;
  for (uint32_t i = 0; !member && i < p->ngroups_; ++i)
    member = p->groups_[i] == gid;
#endif
  return dir.i_mode & (member ? bit << 3 : bit);
}

bool Ext4Fs::valid_dirent(const Ext4DirEntryHead& de, uint32_t off) const {
  if (de.rec_len < dirent_min_rec(de.name_len) || off + de.rec_len > block_size_ ||
      de.rec_len % 4) return false;
#ifdef DAVEOS_EXT4_SERVICE
  if (de.inode > sb_->s_inodes_count) return false;
  if (de.inode && de.inode < EXT4_DEFAULT_FIRST_INO) {
    const char* name = reinterpret_cast<const char*>(scratch_ + off + 8);
    return de.inode == EXT4_ROOT_INO && name_is_dot({name, de.name_len});
  }
#endif
  return true;
}

KResult<uint32_t> Ext4Fs::dir_lookup_one(uint32_t dir_ino,
                                         std::string_view name) const {
  Ext4Inode dir{};
  if (auto st = read_inode(dir_ino, &dir); !st) {
    return kerr_t<uint32_t>(st.error());
  }
  if ((dir.i_mode & VFS_S_IFMT) != VFS_S_IFDIR) {
    return kerr_t<uint32_t>(KError::Inval);
  }
  if (!directory_access(dir, 1)) return kerr_t<uint32_t>(KError::Acces);
  uint64_t dsize = inode_size_bytes(dir);
  uint32_t nblocks =
      static_cast<uint32_t>((dsize + block_size_ - 1) / block_size_);
  for (uint32_t lb = 0; lb < nblocks; lb++) {
    ExtentRun run{};
    if (auto st = extent_lookup(dir, lb, 1, &run); !st)
      return kerr_t<uint32_t>(st.error());
    if (!run.phys_block) continue;
    if (auto st = read_fs_blocks(run.phys_block, 1, scratch_); !st) {
      return kerr_t<uint32_t>(st.error());
    }
    uint32_t off = 0;
    while (off + 8 <= block_size_) {
      Ext4DirEntryHead de{};
      memcpy(&de, scratch_ + off, sizeof(de));
      if (!valid_dirent(de, off)) return kerr_t<uint32_t>(KError::Inval);
      if (de.inode != 0 && de.name_len == name.size() &&
          memcmp(scratch_ + off + 8, name.data(), name.size()) == 0) {
        return de.inode;
      }
      off += de.rec_len;
    }
  }
  return kerr_t<uint32_t>(KError::NotFound);
}

KStatus Ext4Fs::dir_add_entry(uint32_t dir_ino, uint32_t child_ino,
                              std::string_view name, uint8_t ftype) {
  if (name.empty() || name.size() > EXT4_NAME_LEN) {
    return kerr(KError::Inval);
  }
  Ext4Inode dir{};
  if (auto st = read_inode(dir_ino, &dir); !st) {
    return st;
  }
  if ((dir.i_mode & VFS_S_IFMT) != VFS_S_IFDIR) {
    return kerr(KError::Inval);
  }
#ifdef DAVEOS_EXT4_SERVICE
  if (!valid_leaf(name)) return kerr(KError::Inval);
  if (!directory_access(dir, 2)) return kerr(KError::Acces);
#endif
  auto existing = dir_lookup_one(dir_ino, name);
  if (existing) {
    return kerr(KError::Exist);
  }
  if (existing.error() != KError::NotFound) return kerr(existing.error());

  uint16_t need = dirent_min_rec(static_cast<uint8_t>(name.size()));
  uint64_t dsize = inode_size_bytes(dir);
  uint32_t nblocks =
      static_cast<uint32_t>((dsize + block_size_ - 1) / block_size_);
  if (dsize == 0) {
    nblocks = 0;
  }

  auto try_fit = [&](uint32_t lb, uint32_t phys) -> KStatus {
    if (auto st = read_fs_blocks(phys, 1, scratch_); !st) {
      return st;
    }
    uint32_t off = 0;
    while (off + 8 <= block_size_) {
      Ext4DirEntryHead de{};
      memcpy(&de, scratch_ + off, sizeof(de));
      if (!valid_dirent(de, off)) {
        return kerr(KError::Inval);
      }
      uint16_t used =
          de.inode == 0 ? 0 : dirent_min_rec(de.name_len);
      uint16_t spare = static_cast<uint16_t>(de.rec_len - used);
      if (spare >= need) {
        if (de.inode != 0 && used > 0) {
          de.rec_len = used;
          memcpy(scratch_ + off, &de, sizeof(de));
          off += used;
          spare = static_cast<uint16_t>(spare);
        }
        Ext4DirEntryHead neu{};
        neu.inode = child_ino;
        neu.rec_len = spare;
        neu.name_len = static_cast<uint8_t>(name.size());
        neu.file_type = ftype;
        memcpy(scratch_ + off, &neu, sizeof(neu));
        memcpy(scratch_ + off + 8, name.data(), name.size());
        if (auto st = write_fs_blocks(phys, 1, scratch_); !st) {
          return st;
        }
        uint32_t sec = 0;
        uint32_t extra = 0;
        encode_time_ns(now_ns(), &sec, &extra);
        dir.i_mtime = sec;
        dir.i_ctime = sec;
        if (inode_size_ >= 256) {
          dir.i_mtime_extra = extra;
          dir.i_ctime_extra = extra;
        }
        return write_inode(dir_ino, dir);
      }
      if (off + de.rec_len >= block_size_) {
        break;
      }
      off += de.rec_len;
    }
    return kerr(KError::Nomem);
  };

  for (uint32_t lb = 0; lb < nblocks; lb++) {
    auto phys = extent_get_or_alloc(&dir, dir_ino, lb);
    if (!phys) {
      return kerr(phys.error());
    }
    auto st = try_fit(lb, *phys);
    if (st) {
      return st;
    }
    if (st.error() != KError::Nomem) {
      return st;
    }
  }

  /* Append a new directory block. */
  uint32_t lb = nblocks;
  auto phys = extent_get_or_alloc(&dir, dir_ino, lb);
  if (!phys) {
    return kerr(phys.error());
  }
  memset(scratch_, 0, block_size_);
  Ext4DirEntryHead neu{};
  neu.inode = child_ino;
  neu.rec_len = static_cast<uint16_t>(block_size_);
  neu.name_len = static_cast<uint8_t>(name.size());
  neu.file_type = ftype;
  memcpy(scratch_, &neu, sizeof(neu));
  memcpy(scratch_ + 8, name.data(), name.size());
  if (auto st = write_fs_blocks(*phys, 1, scratch_); !st) {
    return st;
  }
  set_inode_size_bytes(&dir, static_cast<uint64_t>(lb + 1) * block_size_);
  uint32_t sec = 0;
  uint32_t extra = 0;
  encode_time_ns(now_ns(), &sec, &extra);
  dir.i_mtime = sec;
  dir.i_ctime = sec;
  if (inode_size_ >= 256) {
    dir.i_mtime_extra = extra;
    dir.i_ctime_extra = extra;
  }
  return write_inode(dir_ino, dir);
}

KStatus Ext4Fs::dir_remove_entry(uint32_t dir_ino, std::string_view name,
                                 uint32_t* removed_ino) {
  if (removed_ino != nullptr) {
    *removed_ino = 0;
  }
  Ext4Inode dir{};
  if (auto st = read_inode(dir_ino, &dir); !st) {
    return st;
  }
  if ((dir.i_mode & VFS_S_IFMT) != VFS_S_IFDIR) return kerr(KError::NotDir);
  uint64_t dsize = inode_size_bytes(dir);
  uint32_t nblocks =
      static_cast<uint32_t>((dsize + block_size_ - 1) / block_size_);
  for (uint32_t lb = 0; lb < nblocks; lb++) {
    ExtentRun run{};
    if (auto st = extent_lookup(dir, lb, 1, &run); !st) return st;
    if (!run.phys_block) continue;
    if (auto st = read_fs_blocks(run.phys_block, 1, scratch_); !st) {
      return st;
    }
    uint32_t off = 0;
    uint32_t prev_off = UINT32_MAX;
    while (off + 8 <= block_size_) {
      Ext4DirEntryHead de{};
      memcpy(&de, scratch_ + off, sizeof(de));
      if (!valid_dirent(de, off)) return kerr(KError::Inval);
      if (de.inode != 0 && de.name_len == name.size() &&
          memcmp(scratch_ + off + 8, name.data(), name.size()) == 0) {
        if (removed_ino != nullptr) {
          *removed_ino = de.inode;
        }
        if (prev_off != UINT32_MAX) {
          Ext4DirEntryHead prev{};
          memcpy(&prev, scratch_ + prev_off, sizeof(prev));
          prev.rec_len =
              static_cast<uint16_t>(prev.rec_len + de.rec_len);
          memcpy(scratch_ + prev_off, &prev, sizeof(prev));
        } else {
          de.inode = 0;
          de.name_len = 0;
          de.file_type = 0;
          memcpy(scratch_ + off, &de, sizeof(de));
        }
        if (auto st = write_fs_blocks(run.phys_block, 1, scratch_); !st) {
          return st;
        }
        uint32_t sec = 0;
        uint32_t extra = 0;
        encode_time_ns(now_ns(), &sec, &extra);
        dir.i_mtime = sec;
        dir.i_ctime = sec;
        if (inode_size_ >= 256) {
          dir.i_mtime_extra = extra;
          dir.i_ctime_extra = extra;
        }
        return write_inode(dir_ino, dir);
      }
      prev_off = off;
      if (off + de.rec_len >= block_size_) {
        break;
      }
      off += de.rec_len;
    }
  }
  return kerr(KError::NotFound);
}

KResult<bool> Ext4Fs::dir_is_empty(uint32_t dir_ino) const {
  Ext4Inode dir{};
  if (auto st = read_inode(dir_ino, &dir); !st) {
    return kerr_t<bool>(st.error());
  }
  uint64_t dsize = inode_size_bytes(dir);
  uint32_t nblocks =
      static_cast<uint32_t>((dsize + block_size_ - 1) / block_size_);
  for (uint32_t lb = 0; lb < nblocks; lb++) {
    ExtentRun run{};
    if (auto st = extent_lookup(dir, lb, 1, &run); !st)
      return kerr_t<bool>(st.error());
    if (!run.phys_block) continue;
    if (auto st = read_fs_blocks(run.phys_block, 1, scratch_); !st) {
      return kerr_t<bool>(st.error());
    }
    uint32_t off = 0;
    while (off + 8 <= block_size_) {
      Ext4DirEntryHead de{};
      memcpy(&de, scratch_ + off, sizeof(de));
      if (!valid_dirent(de, off)) return kerr_t<bool>(KError::Inval);
      if (de.inode != 0) {
        std::string_view nm{reinterpret_cast<char*>(scratch_ + off + 8), de.name_len};
        if (!name_is_dot(nm)) {
          return false;
        }
      }
      if (off + de.rec_len >= block_size_) {
        break;
      }
      off += de.rec_len;
    }
  }
  return true;
}

void Ext4Fs::unmount() {
  journal_close();
  free_cache();
  dev_ = nullptr;
  block_size_ = EXT4_DEFAULT_BLOCK_SIZE;
  sectors_per_block_ = EXT4_DEFAULT_BLOCK_SIZE / BLOCK_SIZE;
  num_groups_ = 0;
  total_blocks_ = 0;
  block_alloc_hint_ = 0;
}

KStatus Ext4Fs::mount(BlockDevice& dev, size_t cache_slots) {
  unmount();
  Ext4SuperBlock super{};
  if (auto st = read_super(dev, &super); !st) return st;
  auto* probe = &super;
  block_size_ = 1024u << probe->s_log_block_size;
  if (block_size_ != 1024 && block_size_ != 2048 && block_size_ != 4096) {
    return kerr(KError::Inval);
  }
  sectors_per_block_ = block_size_ / static_cast<uint32_t>(BLOCK_SIZE);
  total_blocks_ = probe->s_blocks_count_lo;
  if ((probe->s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) != 0 &&
      probe->s_blocks_count_hi != 0) {
    return kerr(KError::Inval);
  }
  if (probe->s_blocks_per_group == 0 || probe->s_inodes_per_group == 0) {
    return kerr(KError::Inval);
  }
  /* Bitmaps occupy exactly one block; larger per-group counts would index
   * past the cached bitmap page. */
  if (probe->s_blocks_per_group > block_size_ * 8 ||
      probe->s_inodes_per_group > block_size_ * 8) {
    return kerr(KError::Inval);
  }
  num_groups_ =
      (total_blocks_ - probe->s_first_data_block + probe->s_blocks_per_group - 1) /
      probe->s_blocks_per_group;
  if (num_groups_ == 0) {
    return kerr(KError::Inval);
  }
  desc_size_ = probe->s_desc_size == 0 ? 32 : probe->s_desc_size;
  if (desc_size_ != 32 && desc_size_ != 64) {
    return kerr(KError::Inval);
  }
  inode_size_ =
      probe->s_inode_size == 0 ? EXT4_GOOD_OLD_INODE_SIZE : probe->s_inode_size;
  if (inode_size_ < 128 || (inode_size_ & (inode_size_ - 1)) != 0) {
    return kerr(KError::Inval);
  }
  if (block_size_ > 1024) {
    gdt_first_block_ = 1;
  } else {
    gdt_first_block_ = probe->s_first_data_block + 1;
  }
  if (total_blocks_ > dev.block_count() / sectors_per_block_) {
    return kerr(KError::Inval);
  }
  dev_ = &dev;
  init_cache(cache_slots);
  if (scratch_ == nullptr || scratch2_ == nullptr || sb_ == nullptr) {
    unmount();
    return kerr(KError::Nomem);
  }
  memcpy(sb_, probe, sizeof(*sb_));
  if (auto st = validate_groups(); !st) {
    unmount();
    return st;
  }
  Ext4Inode root{};
  if (auto st = read_inode(EXT4_ROOT_INO, &root); !st) {
    unmount();
    return st;
  }
  if ((root.i_mode & VFS_S_IFMT) != VFS_S_IFDIR) {
    unmount();
    return kerr(KError::Inval);
  }
  if (auto st = journal_open(); !st) {
    unmount();
    return st;
  }
  return kok();
}

#ifndef DAVEOS_EXT4_SERVICE
KStatus Ext4Fs::format(BlockDevice& dev, uint32_t ninodes) {
  unmount();
  uint32_t nsectors = dev.block_count();
  if (nsectors < 16) {
    return kerr(KError::Inval);
  }
  block_size_ = EXT4_DEFAULT_BLOCK_SIZE;
  sectors_per_block_ = block_size_ / static_cast<uint32_t>(BLOCK_SIZE);
  total_blocks_ = nsectors / sectors_per_block_;
  if (total_blocks_ < 16) {
    return kerr(KError::Inval);
  }

  uint32_t blocks_per_group = block_size_ * 8; /* bitmap bits */
  if (blocks_per_group > total_blocks_) {
    blocks_per_group = total_blocks_;
  }
  /* Keep a power-of-two-ish group size for the bitmap block. */
  if (blocks_per_group < 8) {
    blocks_per_group = total_blocks_;
  }
  num_groups_ =
      (total_blocks_ + blocks_per_group - 1) / blocks_per_group;

  uint32_t inodes_per_block = block_size_ / EXT4_DEFAULT_INODE_SIZE;
  if (ninodes == 0) {
    ninodes = total_blocks_ / 4;
    if (ninodes < 32) {
      ninodes = 32;
    }
    if (ninodes > 8192 * num_groups_) {
      ninodes = 8192 * num_groups_;
    }
  }
  uint32_t inodes_per_group =
      (ninodes + num_groups_ - 1) / num_groups_;
  inodes_per_group =
      ((inodes_per_group + inodes_per_block - 1) / inodes_per_block) *
      inodes_per_block;
  if (inodes_per_group < inodes_per_block) {
    inodes_per_group = inodes_per_block;
  }
  ninodes = inodes_per_group * num_groups_;

  uint32_t inode_table_blocks = inodes_per_group / inodes_per_block;
  uint32_t gdt_blocks =
      (num_groups_ * 32 + block_size_ - 1) / block_size_;
  /* Per-group metadata: bitmap + imap + inode table (+ shared super/gdt). */
  uint32_t meta0 = 1 /*super block0*/ + gdt_blocks + 1 + 1 + inode_table_blocks;
  if (meta0 + 2 > total_blocks_) {
    return kerr(KError::Nomem);
  }

  /* Bind sb_/scratch via init_cache before filling the superblock. */
  dev_ = &dev;
  init_cache(0);
  if (scratch_ == nullptr || scratch2_ == nullptr || sb_ == nullptr) {
    unmount();
    return kerr(KError::Nomem);
  }
  memset(sb_, 0, sizeof(*sb_));
  sb_->s_inodes_count = ninodes;
  sb_->s_blocks_count_lo = total_blocks_;
  sb_->s_r_blocks_count_lo = 0;
  sb_->s_first_data_block = 0;
  sb_->s_log_block_size = 2; /* 4096 */
  sb_->s_log_cluster_size = 2;
  sb_->s_blocks_per_group = blocks_per_group;
  sb_->s_clusters_per_group = blocks_per_group;
  sb_->s_inodes_per_group = inodes_per_group;
  sb_->s_mtime = now_sec();
  sb_->s_wtime = sb_->s_mtime;
  sb_->s_mnt_count = 0;
  sb_->s_max_mnt_count = 0xffff;
  sb_->s_magic = EXT4_SUPER_MAGIC;
  sb_->s_state = EXT4_VALID_FS;
  sb_->s_errors = EXT4_ERRORS_CONTINUE;
  sb_->s_rev_level = EXT4_DYNAMIC_REV;
  sb_->s_first_ino = EXT4_DEFAULT_FIRST_INO;
  sb_->s_inode_size = EXT4_DEFAULT_INODE_SIZE;
  sb_->s_feature_compat = 0;
  sb_->s_feature_incompat =
      EXT4_FEATURE_INCOMPAT_FILETYPE | EXT4_FEATURE_INCOMPAT_EXTENTS;
  sb_->s_feature_ro_compat = EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER |
                            EXT4_FEATURE_RO_COMPAT_LARGE_FILE |
                            EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE;
  sb_->s_desc_size = 32;
  sb_->s_min_extra_isize = 32;
  sb_->s_want_extra_isize = 32;
  sb_->s_mkfs_time = sb_->s_mtime;
  memcpy(sb_->s_volume_name, "daveos", 6);
  desc_size_ = 32;
  inode_size_ = EXT4_DEFAULT_INODE_SIZE;
  gdt_first_block_ = 1;

  /* Zero the whole volume in chunks via write_sectors. */
  {
    memset(scratch_, 0, block_size_);
    for (uint32_t s = 0; s < nsectors;) {
      uint32_t n = nsectors - s;
      if (n > sectors_per_block_) {
        n = sectors_per_block_;
      }
      if (auto st = dev.write_sectors(s, n, scratch_); !st) {
        unmount();
        return st;
      }
      s += n;
    }
  }

  /* Write empty GDT block(s), bitmaps, inode tables per group. */
  uint32_t free_blocks = 0;
  uint32_t free_inodes = 0;
  for (uint32_t g = 0; g < num_groups_; g++) {
    uint32_t group_first = g * blocks_per_group;
    uint32_t group_count = blocks_per_group;
    if (group_first >= total_blocks_) {
      break;
    }
    if (group_first + group_count > total_blocks_) {
      group_count = total_blocks_ - group_first;
    }

    uint32_t bmap_blk;
    uint32_t imap_blk;
    uint32_t itable_blk;
    if (g == 0) {
      bmap_blk = 1 + gdt_blocks;
      imap_blk = bmap_blk + 1;
      itable_blk = imap_blk + 1;
    } else {
      /* No backup super for simplicity (sparse_super: only group 0). */
      bmap_blk = group_first;
      imap_blk = bmap_blk + 1;
      itable_blk = imap_blk + 1;
    }
    uint32_t first_data = itable_blk + inode_table_blocks;
    memset(scratch_, 0xff, block_size_); /* mark all used, then clear free */
    uint32_t gfree = 0;
    for (uint32_t bit = 0; bit < group_count; bit++) {
      uint32_t abs = group_first + bit;
      bool used = abs < first_data || abs >= group_first + group_count ||
                  abs >= total_blocks_;
      if (g == 0 && abs < first_data) {
        used = true;
      }
      if (g != 0 && abs < first_data) {
        used = true;
      }
      if (!used) {
        uint32_t byte = bit / 8;
        uint8_t mask = static_cast<uint8_t>(1u << (bit % 8));
        scratch_[byte] = static_cast<uint8_t>(scratch_[byte] & static_cast<uint8_t>(~mask));
        gfree++;
        free_blocks++;
      }
    }
    if (auto st = write_fs_blocks(bmap_blk, 1, scratch_); !st) {
      unmount();
      return st;
    }
    memset(scratch2_, 0, block_size_);
    uint32_t free_i = inodes_per_group;
    for (uint32_t bit = 0; bit < inodes_per_group; bit++) {
      uint32_t ino = g * inodes_per_group + bit + 1;
      bool used = false;
      if (g == 0 && ino < EXT4_DEFAULT_FIRST_INO) {
        used = true; /* reserved 1..10 */
      }
      if (ino > ninodes) {
        used = true;
      }
      if (used) {
        uint32_t byte = bit / 8;
        uint8_t mask = static_cast<uint8_t>(1u << (bit % 8));
        scratch2_[byte] = static_cast<uint8_t>(scratch2_[byte] | mask);
        if (free_i > 0) {
          free_i--;
        }
      }
    }
    if (auto st = write_fs_blocks(imap_blk, 1, scratch2_); !st) {
      unmount();
      return st;
    }
    free_inodes += free_i;
    for (uint32_t i = 0; i < inode_table_blocks; i++) {
      if (auto st = write_fs_blocks(itable_blk + i, 1, pmm.zero_page()); !st) {
        unmount();
        return st;
      }
    }

    Ext4GroupDesc gd{};
    memset(&gd, 0, sizeof(gd));
    gd.bg_block_bitmap_lo = bmap_blk;
    gd.bg_inode_bitmap_lo = imap_blk;
    gd.bg_inode_table_lo = itable_blk;
    gd.bg_free_blocks_count_lo = static_cast<uint16_t>(gfree);
    gd.bg_free_inodes_count_lo = static_cast<uint16_t>(free_i);
    gd.bg_used_dirs_count_lo = 0;

    /* Write group descriptor into GDT. */
    if (g == 0) {
      memset(scratch2_, 0, block_size_);
    } else {
      if (auto st = read_fs_blocks(gdt_first_block_, 1, scratch2_); !st) {
        unmount();
        return st;
      }
    }
    memcpy(scratch2_ + g * 32, &gd, 32);
    if (auto st = write_fs_blocks(gdt_first_block_, 1, scratch2_); !st) {
      unmount();
      return st;
    }
  }

  /* Recompute free_blocks from sum of groups (already tracked). */
  sb_->s_free_blocks_count_lo = free_blocks;
  sb_->s_free_inodes_count = free_inodes;
  if (auto st = flush_super(); !st) {
    unmount();
    return st;
  }

  /* Create root directory inode 2. */
  Ext4Inode root{};
  memset(&root, 0, sizeof(root));
  root.i_mode = static_cast<uint16_t>(VFS_S_IFDIR | 0755);
  root.i_links_count = 2; /* . and child's .. will bump */
  root.i_extra_isize = 32;
  init_empty_extents(&root);
  uint32_t sec = now_sec();
  root.i_atime = root.i_ctime = root.i_mtime = root.i_crtime = sec;

  auto rblk = alloc_block(0);
  if (!rblk) {
    unmount();
    return kerr(rblk.error());
  }
  /* Manually account: alloc_block already zeroed and updated free counts.
   * Insert extent for logical 0. */
  {
    auto* eh = reinterpret_cast<Ext4ExtentHeader*>(root.i_block);
    auto* ext = reinterpret_cast<Ext4Extent*>(eh + 1);
    ext[0].ee_block = 0;
    ext[0].ee_len = 1;
    set_extent_phys(&ext[0], *rblk);
    eh->eh_entries = 1;
    root.i_blocks_lo = sectors_per_block_;
    set_inode_size_bytes(&root, block_size_);
  }
  memset(scratch_, 0, block_size_);
  /* "." */
  Ext4DirEntryHead dot{};
  dot.inode = EXT4_ROOT_INO;
  dot.rec_len = 12;
  dot.name_len = 1;
  dot.file_type = EXT4_FT_DIR;
  memcpy(scratch_, &dot, sizeof(dot));
  scratch_[8] = '.';
  /* ".." */
  Ext4DirEntryHead dotdot{};
  dotdot.inode = EXT4_ROOT_INO;
  dotdot.rec_len = static_cast<uint16_t>(block_size_ - 12);
  dotdot.name_len = 2;
  dotdot.file_type = EXT4_FT_DIR;
  memcpy(scratch_ + 12, &dotdot, sizeof(dotdot));
  scratch_[20] = '.';
  scratch_[21] = '.';
  if (auto st = write_fs_blocks(*rblk, 1, scratch_); !st) {
    unmount();
    return st;
  }

  /* Mark inode 2 used (already reserved in bitmap) and write inode. */
  if (auto st = write_inode(EXT4_ROOT_INO, root); !st) {
    unmount();
    return st;
  }

  /* Update group 0 used_dirs and free_inodes: root was reserved so free_i
   * already excluded inodes 1..10; root is among them. used_dirs = 1. */
  Ext4GroupDesc gd0{};
  if (auto st = read_group_desc(0, &gd0); !st) {
    unmount();
    return st;
  }
  gd0.bg_used_dirs_count_lo = 1;
  if (auto st = write_group_desc(0, gd0); !st) {
    unmount();
    return st;
  }

  if (auto st = journal_create(); !st) {
    unmount();
    return st;
  }

  /* Keep mounted after format. */
  return kok();
}
#endif

KResult<FsNodeId> Ext4Fs::lookup_at(FsNodeId dir, std::string_view name) const {
  FsLockScope fs_scope(fs_lock_);
  name = skip_slashes(name);
  if (name.empty()) {
    return dir;
  }
  uint32_t cur = dir;
  while (!name.empty()) {
    std::string_view comp = next_component(&name);
    if (comp.empty() || comp == ".") {
      continue;
    }
    auto next = dir_lookup_one(cur, comp);
    if (!next) {
      return next;
    }
    cur = *next;
  }
  return cur;
}

KStatus Ext4Fs::mkdir_at(FsNodeId dir, std::string_view name) {
  FsNodeId id;
  return mkdir_impl(dir, name, 0755, &id);
}

KStatus Ext4Fs::mkdir_impl(FsNodeId dir, std::string_view name, uint32_t mode,
                           FsNodeId* id) {
  FsLockScope fs_scope(fs_lock_);
  if (name.empty() || name.size() > EXT4_NAME_LEN || name_is_dot(name)) {
    return kerr(KError::Inval);
  }
  if (auto existing = dir_lookup_one(dir, name); existing) {
    return kerr(KError::Exist);
  } else if (existing.error() != KError::NotFound) {
    return kerr(existing.error());
  }
  JournalScope journal_scope(*this);
  auto ino = alloc_inode((dir - 1) / sb_->s_inodes_per_group, true);
  if (!ino) {
    return kerr(ino.error());
  }
  Ext4Inode child{};
  memset(&child, 0, sizeof(child));
  child.i_mode = static_cast<uint16_t>(VFS_S_IFDIR | (mode & 07777));
  init_owner(child);
  child.i_links_count = 2; /* . and .. */
  child.i_extra_isize = 32;
  init_empty_extents(&child);
  uint32_t sec = 0;
  uint32_t extra = 0;
  encode_time_ns(now_ns(), &sec, &extra);
  child.i_atime = child.i_ctime = child.i_mtime = child.i_crtime = sec;
  if (inode_size_ >= 256) {
    child.i_atime_extra = child.i_ctime_extra = child.i_mtime_extra =
        child.i_crtime_extra = extra;
  }

  auto dblk = alloc_block((dir - 1) / sb_->s_inodes_per_group);
  if (!dblk) {
    (void)free_inode(*ino, true);
    return kerr(dblk.error());
  }
  auto* eh = reinterpret_cast<Ext4ExtentHeader*>(child.i_block);
  auto* ext = reinterpret_cast<Ext4Extent*>(eh + 1);
  ext[0].ee_block = 0;
  ext[0].ee_len = 1;
  set_extent_phys(&ext[0], *dblk);
  eh->eh_entries = 1;
  child.i_blocks_lo = sectors_per_block_;
  set_inode_size_bytes(&child, block_size_);
  memset(scratch_, 0, block_size_);
  Ext4DirEntryHead dot{};
  dot.inode = *ino;
  dot.rec_len = 12;
  dot.name_len = 1;
  dot.file_type = EXT4_FT_DIR;
  memcpy(scratch_, &dot, sizeof(dot));
  scratch_[8] = '.';
  Ext4DirEntryHead dotdot{};
  dotdot.inode = dir;
  dotdot.rec_len = static_cast<uint16_t>(block_size_ - 12);
  dotdot.name_len = 2;
  dotdot.file_type = EXT4_FT_DIR;
  memcpy(scratch_ + 12, &dotdot, sizeof(dotdot));
  scratch_[20] = '.';
  scratch_[21] = '.';
  if (auto st = write_fs_blocks(*dblk, 1, scratch_); !st) {
    (void)free_block(*dblk);
    (void)free_inode(*ino, true);
    return st;
  }
  if (auto st = write_inode(*ino, child); !st) {
    (void)free_block(*dblk);
    (void)free_inode(*ino, true);
    return st;
  }
  if (auto st = dir_add_entry(dir, *ino, name, EXT4_FT_DIR); !st) {
    (void)extent_truncate_from(&child, 0);
    (void)free_inode(*ino, true);
    return st;
  }
  Ext4Inode parent{};
  if (auto st = read_inode(dir, &parent); !st) {
    return st;
  }
#ifdef DAVEOS_EXT4_SERVICE
  if (parent.i_links_count == UINT16_MAX) return kerr(KError::Inval);
#endif
  parent.i_links_count++;
  *id = *ino;
  parent.i_ctime = sec;
  if (inode_size_ >= 256) {
    parent.i_ctime_extra = extra;
  }
  return write_inode(dir, parent);
}

KResult<FsNodeId> Ext4Fs::create_file_at(FsNodeId dir, std::string_view name) {
  return create_with_mode(dir, name, false, 0644);
}

KResult<FsNodeId> Ext4Fs::create_with_mode(FsNodeId dir, std::string_view name,
                                          bool directory, uint32_t mode) {
  if (directory) {
    FsNodeId id;
    if (auto st = mkdir_impl(dir, name, mode, &id); !st)
      return kerr_t<FsNodeId>(st.error());
    return id;
  }
  FsLockScope fs_scope(fs_lock_);
  if (name.empty() || name.size() > EXT4_NAME_LEN || name_is_dot(name)) {
    return kerr_t<FsNodeId>(KError::Inval);
  }
  if (auto existing = dir_lookup_one(dir, name); existing) {
    return kerr_t<FsNodeId>(KError::Exist);
  } else if (existing.error() != KError::NotFound) {
    return kerr_t<FsNodeId>(existing.error());
  }
  JournalScope journal_scope(*this);
  auto ino = alloc_inode((dir - 1) / sb_->s_inodes_per_group, false);
  if (!ino) {
    return kerr_t<FsNodeId>(ino.error());
  }
  Ext4Inode node{};
  memset(&node, 0, sizeof(node));
  node.i_mode = static_cast<uint16_t>(VFS_S_IFREG | (mode & 07777));
  init_owner(node);
  node.i_links_count = 1;
  node.i_extra_isize = 32;
  init_empty_extents(&node);
  uint32_t sec = 0;
  uint32_t extra = 0;
  encode_time_ns(now_ns(), &sec, &extra);
  node.i_atime = node.i_ctime = node.i_mtime = node.i_crtime = sec;
  if (inode_size_ >= 256) {
    node.i_atime_extra = node.i_ctime_extra = node.i_mtime_extra =
        node.i_crtime_extra = extra;
  }
  if (auto st = write_inode(*ino, node); !st) {
    (void)free_inode(*ino, false);
    return kerr_t<FsNodeId>(st.error());
  }
  if (auto st = dir_add_entry(dir, *ino, name, EXT4_FT_REG_FILE); !st) {
    (void)free_inode(*ino, false);
    return kerr_t<FsNodeId>(st.error());
  }
  return *ino;
}

KResult<FsNodeId> Ext4Fs::create_special_at(FsNodeId dir, std::string_view name,
                                            uint32_t mode, uint32_t rdev) {
  FsLockScope fs_scope(fs_lock_);
  uint32_t type = mode & VFS_S_IFMT;
  if (type != VFS_S_IFCHR && type != VFS_S_IFBLK) {
    return kerr_t<FsNodeId>(KError::Inval);
  }
  if (name.empty() || name.size() > EXT4_NAME_LEN || name_is_dot(name)) {
    return kerr_t<FsNodeId>(KError::Inval);
  }
  if (auto existing = dir_lookup_one(dir, name); existing) {
    return kerr_t<FsNodeId>(KError::Exist);
  } else if (existing.error() != KError::NotFound) {
    return kerr_t<FsNodeId>(existing.error());
  }
  JournalScope journal_scope(*this);
  auto ino = alloc_inode((dir - 1) / sb_->s_inodes_per_group, false);
  if (!ino) {
    return kerr_t<FsNodeId>(ino.error());
  }
  Ext4Inode node{};
  memset(&node, 0, sizeof(node));
  node.i_mode = static_cast<uint16_t>(mode);
  init_owner(node);
  node.i_links_count = 1;
  node.i_extra_isize = 32;
  node.i_block[0] = rdev; /* no EXTENTS_FL */
  uint32_t sec = 0;
  uint32_t extra = 0;
  encode_time_ns(now_ns(), &sec, &extra);
  node.i_atime = node.i_ctime = node.i_mtime = node.i_crtime = sec;
  if (inode_size_ >= 256) {
    node.i_atime_extra = node.i_ctime_extra = node.i_mtime_extra =
        node.i_crtime_extra = extra;
  }
  if (auto st = write_inode(*ino, node); !st) {
    (void)free_inode(*ino, false);
    return kerr_t<FsNodeId>(st.error());
  }
  if (auto st =
          dir_add_entry(dir, *ino, name, mode_to_ftype(mode)); !st) {
    (void)free_inode(*ino, false);
    return kerr_t<FsNodeId>(st.error());
  }
  return *ino;
}

KResult<FsNodeId> Ext4Fs::create_symlink_at(FsNodeId dir, std::string_view name,
                                            std::string_view target) {
  FsLockScope fs_scope(fs_lock_);
#ifdef DAVEOS_EXT4_SERVICE
  if (target.size() >= VFS_NAME_MAX || target.find('\0') != std::string_view::npos)
    return kerr_t<FsNodeId>(KError::Inval);
#endif
  if (target.empty() || name.empty() || name.size() > EXT4_NAME_LEN ||
      name_is_dot(name)) {
    return kerr_t<FsNodeId>(KError::Inval);
  }
  if (auto existing = dir_lookup_one(dir, name); existing) {
    return kerr_t<FsNodeId>(KError::Exist);
  } else if (existing.error() != KError::NotFound) {
    return kerr_t<FsNodeId>(existing.error());
  }
  JournalScope journal_scope(*this);
  auto ino = alloc_inode((dir - 1) / sb_->s_inodes_per_group, false);
  if (!ino) {
    return kerr_t<FsNodeId>(ino.error());
  }
  Ext4Inode node{};
  memset(&node, 0, sizeof(node));
  node.i_mode = static_cast<uint16_t>(VFS_S_IFLNK | 0777);
  init_owner(node);
  node.i_links_count = 1;
  node.i_extra_isize = 32;
  uint32_t sec = 0;
  uint32_t extra = 0;
  encode_time_ns(now_ns(), &sec, &extra);
  node.i_atime = node.i_ctime = node.i_mtime = node.i_crtime = sec;
  if (inode_size_ >= 256) {
    node.i_atime_extra = node.i_ctime_extra = node.i_mtime_extra =
        node.i_crtime_extra = extra;
  }
  if (target.size() < EXT4_FAST_SYMLINK_MAX) {
    memcpy(node.i_block, target.data(), target.size());
    set_inode_size_bytes(&node, target.size());
  } else {
    init_empty_extents(&node);
    if (auto st = write_inode(*ino, node); !st) {
      (void)free_inode(*ino, false);
      return kerr_t<FsNodeId>(st.error());
    }
    auto n = write_kernel_locked(*ino, 0, target.data(), target.size());
    if (!n || *n != target.size()) {
      Ext4Inode scratch_{};
      if (read_inode(*ino, &scratch_)) {
        (void)extent_truncate_from(&scratch_, 0);
      }
      (void)free_inode(*ino, false);
      return kerr_t<FsNodeId>(n ? KError::Nomem : n.error());
    }
    if (auto st = dir_add_entry(dir, *ino, name, EXT4_FT_SYMLINK); !st) {
      Ext4Inode scratch_{};
      if (read_inode(*ino, &scratch_)) {
        (void)extent_truncate_from(&scratch_, 0);
      }
      (void)free_inode(*ino, false);
      return kerr_t<FsNodeId>(st.error());
    }
    return *ino;
  }
  if (auto st = write_inode(*ino, node); !st) {
    (void)free_inode(*ino, false);
    return kerr_t<FsNodeId>(st.error());
  }
  if (auto st = dir_add_entry(dir, *ino, name, EXT4_FT_SYMLINK); !st) {
    (void)free_inode(*ino, false);
    return kerr_t<FsNodeId>(st.error());
  }
  return *ino;
}

KStatus Ext4Fs::hardlink_at(FsNodeId dir, std::string_view name,
                            FsNodeId target) {
  FsLockScope fs_scope(fs_lock_);
  if (name.empty() || name.size() > EXT4_NAME_LEN || name_is_dot(name)) {
    return kerr(KError::Inval);
  }
  if (auto existing = dir_lookup_one(dir, name); existing) {
    return kerr(KError::Exist);
  } else if (existing.error() != KError::NotFound) {
    return kerr(existing.error());
  }
  JournalScope journal_scope(*this);
  Ext4Inode node{};
  if (auto st = read_inode(target, &node); !st) {
    return st;
  }
  if (node.i_mode == 0 || (node.i_mode & VFS_S_IFMT) == VFS_S_IFDIR) {
    return kerr(KError::Inval);
  }
#ifdef DAVEOS_EXT4_SERVICE
  if ((node.i_mode & VFS_S_IFMT) != VFS_S_IFREG || !node.i_links_count ||
      node.i_links_count == UINT16_MAX) return kerr(KError::Inval);
#endif
  if (auto st = dir_add_entry(dir, target, name, mode_to_ftype(node.i_mode));
      !st) {
    return st;
  }
  node.i_links_count++;
  uint32_t sec = 0;
  uint32_t extra = 0;
  encode_time_ns(now_ns(), &sec, &extra);
  node.i_ctime = sec;
  if (inode_size_ >= 256) {
    node.i_ctime_extra = extra;
  }
  return write_inode(target, node);
}

#ifndef DAVEOS_EXT4_SERVICE
KRefPtr<Filesystem::ExecLease> Ext4Fs::pin_exec(FsNodeId id) {
  // Only the permanent builtin has a lifetime independent of unmount.
  if (this != &ext4fs) return {};
  FsLockScope fs_scope(fs_lock_);
  return acquire_exec_lease(id);
}

KStatus Ext4Fs::claim_image(Vnode& node, const File& writer) {
  // The secondary builtin may itself be mounted from a loop device.
  if (this != &ext4fs || this != g_root_fs) return kerr(KError::Loop);
  FsLockScope fs_scope(fs_lock_);
  return acquire_image(node, writer);
}
#endif

#ifdef DAVEOS_EXT4_SERVICE
// The endpoint serializes requests. These operations run inside transact(),
// including all parent updates and any reclamation of a replaced inode.
KStatus Ext4Fs::check_remove(FsNodeId dir, const Ext4Inode& child) const {
  Ext4Inode parent{};
  if (auto st = read_inode(dir, &parent); !st) return st;
  if (!directory_access(parent, 2)) return kerr(KError::Acces);
  if ((parent.i_mode & VFS_S_ISVTX) && caller_uid_ &&
      caller_uid_ != inode_uid(parent) && caller_uid_ != inode_uid(child))
    return kerr(KError::Perm);
  const auto type = child.i_mode & VFS_S_IFMT;
  if (!child.i_links_count || (type != VFS_S_IFREG && type != VFS_S_IFLNK &&
                               type != VFS_S_IFDIR)) return kerr(KError::Inval);
  return kok();
}

// mkext4 and mkdir both put "." and ".." first. Update ".." in place,
// without depending on search permission on unrelated ancestors.
KResult<FsNodeId> Ext4Fs::directory_parent(FsNodeId dir, FsNodeId replace) {
  Ext4Inode node{};
  if (auto st = read_inode(dir, &node); !st) return kerr_t<FsNodeId>(st.error());
  if ((node.i_mode & VFS_S_IFMT) != VFS_S_IFDIR)
    return kerr_t<FsNodeId>(KError::NotDir);
  ExtentRun run{};
  if (auto st = extent_lookup(node, 0, 1, &run); !st)
    return kerr_t<FsNodeId>(st.error());
  if (!run.phys_block) return kerr_t<FsNodeId>(KError::Inval);
  if (auto st = read_fs_blocks(run.phys_block, 1, scratch_); !st)
    return kerr_t<FsNodeId>(st.error());
  Ext4DirEntryHead dot{}, parent{};
  memcpy(&dot, scratch_, sizeof(dot));
  if (!valid_dirent(dot, 0) || dot.inode != dir || dot.name_len != 1 ||
      scratch_[8] != '.' || dot.rec_len + 8u > block_size_)
    return kerr_t<FsNodeId>(KError::Inval);
  const uint32_t off = dot.rec_len;
  memcpy(&parent, scratch_ + off, sizeof(parent));
  if (!valid_dirent(parent, off) || !parent.inode || parent.name_len != 2 ||
      memcmp(scratch_ + off + 8, "..", 2) != 0)
    return kerr_t<FsNodeId>(KError::Inval);
  if (replace) {
    memcpy(scratch_ + off, &replace, sizeof(replace));
    if (auto st = write_fs_blocks(run.phys_block, 1, scratch_); !st)
      return kerr_t<FsNodeId>(st.error());
  }
  return parent.inode;
}

KStatus Ext4Fs::adjust_subdirs(FsNodeId dir, int delta) {
  // Re-read after the dirent edits; insertion may have grown the extent tree.
  Ext4Inode parent{};
  if (auto st = read_inode(dir, &parent); !st) return st;
  const int count = parent.i_links_count + delta;
  if (count < 2 || count > UINT16_MAX) return kerr(KError::Inval);
  parent.i_links_count = static_cast<uint16_t>(count);
  return write_inode(dir, parent);
}

KStatus Ext4Fs::unlink_at(FsNodeId dir, std::string_view name) {
  if (!txn_open_ || !valid_leaf(name)) return kerr(KError::Inval);
  auto child = dir_lookup_one(dir, name);
  if (!child) return kerr(child.error());
  Ext4Inode node{};
  if (auto st = read_inode(*child, &node); !st) return st;
  if (auto st = check_remove(dir, node); !st) return st;
  const bool directory = (node.i_mode & VFS_S_IFMT) == VFS_S_IFDIR;
  if (directory) {
    auto parent = directory_parent(*child);
    if (!parent) return kerr(parent.error());
    if (*parent != dir || node.i_links_count != 2) return kerr(KError::Inval);
    auto empty = dir_is_empty(*child);
    if (!empty) return kerr(empty.error());
    if (!*empty) return kerr(KError::Inval);
  }
  if (auto st = dir_remove_entry(dir, name, nullptr); !st) return st;
  if (directory) {
    if (auto st = adjust_subdirs(dir, -1); !st) return st;
  } else if (--node.i_links_count) {
    encode_time_ns(now_ns(), &node.i_ctime, &node.i_ctime_extra);
    return write_inode(*child, node);
  }
  if (auto st = extent_truncate_from(&node, 0); !st) return st;
  return free_inode(*child, directory);
}

KStatus Ext4Fs::rename_at(FsNodeId from, std::string_view name,
                          FsNodeId to, std::string_view new_name) {
  if (!txn_open_ || !valid_leaf(name) || !valid_leaf(new_name))
    return kerr(KError::Inval);
  auto src = dir_lookup_one(from, name);
  if (!src) return kerr(src.error());
  auto dst = dir_lookup_one(to, new_name);
  if (!dst && dst.error() != KError::NotFound) return kerr(dst.error());
  if (dst && *dst == *src) return kok();  // includes two links to one file

  Ext4Inode node{};
  if (auto st = read_inode(*src, &node); !st) return st;
  if (auto st = check_remove(from, node); !st) return st;
  const bool directory = (node.i_mode & VFS_S_IFMT) == VFS_S_IFDIR;
  if (directory && from != to) {
    if (!directory_access(node, 2)) return kerr(KError::Acces);
    // Bound the walk even on an image with a corrupt ".." cycle.
    FsNodeId ancestor = to;
    uint32_t remaining = sb_->s_inodes_count;
    while (ancestor != root_id()) {
      if (ancestor == *src || !remaining) return kerr(KError::Inval);
      --remaining;
      auto parent = directory_parent(ancestor);
      if (!parent) return kerr(parent.error());
      ancestor = *parent;
    }
  }
  if (dst) {
    Ext4Inode victim{};
    if (auto st = read_inode(*dst, &victim); !st) return st;
    if (directory != ((victim.i_mode & VFS_S_IFMT) == VFS_S_IFDIR))
      return kerr(directory ? KError::NotDir : KError::IsDir);
    if (auto st = unlink_at(to, new_name); !st) return st;
  }
  // Removing first can make room for the new name even on a full volume.
  // Nothing is published if any later step fails.
  if (auto st = dir_remove_entry(from, name, nullptr); !st) return st;
  if (auto st = dir_add_entry(to, *src, new_name, mode_to_ftype(node.i_mode)); !st)
    return st;
  if (directory && from != to) {
    auto old_parent = directory_parent(*src, to);
    if (!old_parent) return kerr(old_parent.error());
    if (*old_parent != from) return kerr(KError::Inval);
    if (auto st = adjust_subdirs(from, -1); !st) return st;
    if (auto st = adjust_subdirs(to, 1); !st) return st;
  }
  encode_time_ns(now_ns(), &node.i_ctime, &node.i_ctime_extra);
  return write_inode(*src, node);
}
#else
KStatus Ext4Fs::unlink_at(FsNodeId dir, std::string_view name) {
  FsLockScope fs_scope(fs_lock_);
  JournalScope journal_scope(*this);
  if (name_is_dot(name)) {
    return kerr(KError::Inval);
  }
  if (has_exec_leases() || has_images()) {
    auto victim = dir_lookup_one(dir, name);
    if (!victim) {
      return kerr(victim.error());
    }
    if (image_writer(*victim)) return kerr(KError::Busy);
    if (exec_pinned(*victim)) {
      return kerr(KError::Again);
    }
  }
  uint32_t child = 0;
  if (auto st = dir_remove_entry(dir, name, &child); !st) {
    return st;
  }
  Ext4Inode node{};
  if (auto st = read_inode(child, &node); !st) {
    return st;
  }
  uint32_t type = node.i_mode & VFS_S_IFMT;
  if (type == VFS_S_IFCHR || type == VFS_S_IFBLK) {
    /* Re-add? DaveFs refuses device unlink via higher layers typically.
     * Match DaveFs: allow unlink of specials from dir_remove path.
     * Actually DaveFs dir_remove frees any type. Keep consistent. */
  }
  if (type == VFS_S_IFDIR) {
    auto empty = dir_is_empty(child);
    if (!empty) {
      return kerr(empty.error());
    }
    if (!*empty) {
      /* Restore entry — best effort leave orphan; prefer fail before remove.
       * We already removed; re-add. */
      (void)dir_add_entry(dir, child, name, EXT4_FT_DIR);
      return kerr(KError::Inval);
    }
    Ext4Inode parent{};
    if (read_inode(dir, &parent) && parent.i_links_count > 0) {
      parent.i_links_count--;
      (void)write_inode(dir, parent);
    }
    node.i_links_count = 0;
    (void)extent_truncate_from(&node, 0);
    return free_inode(child, true);
  }
  if (node.i_links_count > 0) {
    node.i_links_count--;
  }
  if (node.i_links_count == 0) {
    if (type == VFS_S_IFREG ||
        (type == VFS_S_IFLNK && (node.i_flags & EXT4_EXTENTS_FL) != 0)) {
      (void)extent_truncate_from(&node, 0);
    }
    return free_inode(child, false);
  }
  uint32_t sec = 0;
  uint32_t extra = 0;
  encode_time_ns(now_ns(), &sec, &extra);
  node.i_ctime = sec;
  if (inode_size_ >= 256) {
    node.i_ctime_extra = extra;
  }
  return write_inode(child, node);
}
#endif

KStatus Ext4Fs::truncate(FsNodeId id, uint32_t new_size) {
  FsLockScope fs_scope(fs_lock_);
  JournalScope journal_scope(*this);
#ifndef DAVEOS_EXT4_SERVICE
  if (image_writer(id)) return kerr(KError::Busy);
#endif
  if (exec_pinned(id)) {
    return kerr(KError::Again);
  }
  Ext4Inode node{};
  if (auto st = read_inode(id, &node); !st) {
    return st;
  }
  if ((node.i_mode & VFS_S_IFMT) != VFS_S_IFREG) {
    return kerr(KError::Inval);
  }
  uint64_t old = inode_size_bytes(node);
  if (new_size < old) {
    uint32_t keep_blocks =
        static_cast<uint32_t>((static_cast<uint64_t>(new_size) + block_size_ - 1) /
                              block_size_);
    if (new_size == 0) {
      keep_blocks = 0;
    }
    if (auto st = extent_truncate_from(&node, keep_blocks); !st) {
      return st;
    }
    if (new_size > 0 && (new_size % block_size_) != 0) {
      uint32_t lb = keep_blocks - 1;
      ExtentRun run{};
      auto clear_tail = [&]() -> KStatus {
        if (auto st = extent_lookup(node, lb, 1, &run); !st) return st;
        if (!run.phys_block) return kok();
        if (auto st = read_fs_blocks(run.phys_block, 1, scratch_); !st) return st;
        uint32_t tail = new_size % block_size_;
        memset(scratch_ + tail, 0, block_size_ - tail);
        return write_fs_blocks(run.phys_block, 1, scratch_);
      };
#ifdef DAVEOS_EXT4_SERVICE
      if (auto st = clear_tail(); !st) return st;
#else
      (void)clear_tail();
#endif
    }
  } else if (new_size > old) {
    /* Sparse grow: just raise size; holes read as zero. */
  }
  set_inode_size_bytes(&node, new_size);
  uint32_t sec = 0;
  uint32_t extra = 0;
  encode_time_ns(now_ns(), &sec, &extra);
  node.i_mtime = node.i_ctime = sec;
  if (inode_size_ >= 256) {
    node.i_mtime_extra = node.i_ctime_extra = extra;
  }
  return write_inode(id, node);
}

KStatus Ext4Fs::set_mode(FsNodeId id, uint32_t mode) {
  FsLockScope fs_scope(fs_lock_);
  JournalScope journal_scope(*this);
  Ext4Inode node{};
  if (auto st = read_inode(id, &node); !st) {
    return st;
  }
  if (node.i_mode == 0) {
    return kerr(KError::NotFound);
  }
#ifdef DAVEOS_EXT4_SERVICE
  if (caller_uid_ && caller_uid_ != inode_uid(node)) return kerr(KError::Perm);
#endif
  node.i_mode = static_cast<uint16_t>((node.i_mode & VFS_S_IFMT) | (mode & 07777u));
  uint32_t sec = 0;
  uint32_t extra = 0;
  encode_time_ns(now_ns(), &sec, &extra);
  node.i_ctime = sec;
  if (inode_size_ >= 256) {
    node.i_ctime_extra = extra;
  }
  return write_inode(id, node);
}

KStatus Ext4Fs::set_mtime(FsNodeId id, int64_t mtime_ns) {
#ifdef DAVEOS_EXT4_SERVICE
  return set_times(id, 0, mtime_ns, false, true);
}

KStatus Ext4Fs::set_times(FsNodeId id, int64_t atime_ns, int64_t mtime_ns,
                          bool change_atime, bool change_mtime) {
  Ext4Inode node{};
  if (auto st = read_inode(id, &node); !st) return st;
  if (!node.i_mode) return kerr(KError::NotFound);
  if (caller_uid_ && caller_uid_ != inode_uid(node)) return kerr(KError::Perm);
  if (change_atime) encode_time_ns(atime_ns, &node.i_atime, &node.i_atime_extra);
  if (change_mtime) encode_time_ns(mtime_ns, &node.i_mtime, &node.i_mtime_extra);
  encode_time_ns(now_ns(), &node.i_ctime, &node.i_ctime_extra);
#else
  FsLockScope fs_scope(fs_lock_);
  JournalScope journal_scope(*this);
  Ext4Inode node{};
  if (auto st = read_inode(id, &node); !st) {
    return st;
  }
  if (node.i_mode == 0) {
    return kerr(KError::NotFound);
  }
  uint32_t sec = 0;
  uint32_t extra = 0;
  encode_time_ns(mtime_ns, &sec, &extra);
  node.i_mtime = sec;
  if (inode_size_ >= 256) {
    node.i_mtime_extra = extra;
  }
#endif
  return write_inode(id, node);
}

KStatus Ext4Fs::set_owner(FsNodeId id, uint32_t uid, uint32_t gid, bool set_uid,
                          bool set_gid) {
  FsLockScope fs_scope(fs_lock_);
  JournalScope journal_scope(*this);
  if (!set_uid && !set_gid) {
    return kok();
  }
#ifdef DAVEOS_EXT4_SERVICE
  if (caller_uid_) return kerr(KError::Perm);
#endif
  Ext4Inode node{};
  if (auto st = read_inode(id, &node); !st) {
    return st;
  }
  if (node.i_mode == 0) {
    return kerr(KError::NotFound);
  }
  if (set_uid) {
    node.i_uid = static_cast<uint16_t>(uid);
    node.i_uid_high = static_cast<uint16_t>(uid >> 16);
  }
  if (set_gid) {
    node.i_gid = static_cast<uint16_t>(gid);
    node.i_gid_high = static_cast<uint16_t>(gid >> 16);
  }
  uint32_t sec = 0;
  uint32_t extra = 0;
  encode_time_ns(now_ns(), &sec, &extra);
  node.i_ctime = sec;
  if (inode_size_ >= 256) {
    node.i_ctime_extra = extra;
  }
  return write_inode(id, node);
}

KStatus Ext4Fs::inode_status(FsNodeId id, DaveWireStatus* out) const {
  FsLockScope fs_scope(fs_lock_);
  Ext4Inode node{};
  if (auto st = read_inode(id, &node); !st) {
    return st;
  }
  if (node.i_mode == 0) {
    return kerr(KError::NotFound);
  }
  memset(out, 0, sizeof(*out));
  out->device = 2;
  out->inode = id;
  out->size = static_cast<uint32_t>(inode_size_bytes(node));
  out->hard_link_count = node.i_links_count == 0 ? 1 : node.i_links_count;
  int64_t m = decode_time_ns(node.i_mtime, node.i_mtime_extra);
  out->modification_time_ns = m;
  out->access_time_ns = decode_time_ns(node.i_atime, node.i_atime_extra);
  out->status_change_time_ns = decode_time_ns(node.i_ctime, node.i_ctime_extra);
  out->mode = node.i_mode;
  out->uid = inode_uid(node);
  out->gid = inode_gid(node);
  uint32_t type = node.i_mode & VFS_S_IFMT;
  if (type == VFS_S_IFCHR || type == VFS_S_IFBLK) {
    out->rdev = node.i_block[0];
  }
  return kok();
}

KStatus Ext4Fs::statfs(DaveOsStatFs* out) const {
  FsLockScope fs_scope(fs_lock_);
#ifdef DAVEOS_EXT4_SERVICE
  // A failed commit leaves the in-memory free counts ahead of the disk.
  // Only replay on a fresh mount can determine which allocations survived.
  if (io_error_ != KError::Ok) return kerr(io_error_);
#endif
  if (out == nullptr || sb_ == nullptr || !mounted()) {
    return kerr(KError::Inval);
  }
  memset(out, 0, sizeof(*out));
  out->bsize = block_size_;
  out->blocks = total_blocks_;
  out->bfree = sb_->s_free_blocks_count_lo;
  uint32_t reserved = sb_->s_r_blocks_count_lo;
  out->bavail = out->bfree > reserved ? out->bfree - reserved : 0;
  out->files = sb_->s_inodes_count;
  out->ffree = sb_->s_free_inodes_count;
  memcpy(out->fstype, "ext4", 5);
  return kok();
}

uint32_t Ext4Fs::inode_mode(FsNodeId id) const {
  FsLockScope fs_scope(fs_lock_);
  Ext4Inode node{};
  if (!read_inode(id, &node) || node.i_mode == 0) {
    return 0;
  }
  return node.i_mode;
}

uint32_t Ext4Fs::inode_rdev(FsNodeId id) const {
  FsLockScope fs_scope(fs_lock_);
  Ext4Inode node{};
  if (!read_inode(id, &node) || node.i_mode == 0) {
    return 0;
  }
  uint32_t type = node.i_mode & VFS_S_IFMT;
  if (type != VFS_S_IFCHR && type != VFS_S_IFBLK) {
    return 0;
  }
  return node.i_block[0];
}

KResult<size_t> Ext4Fs::child_name(FsNodeId dir, FsNodeId child, char* out,
                                   size_t out_len) const {
  FsLockScope fs_scope(fs_lock_);
  if (out_len == 0) {
    return kerr_t<size_t>(KError::Inval);
  }
  Ext4Inode dnode{};
  if (auto st = read_inode(dir, &dnode); !st) {
    return kerr_t<size_t>(st.error());
  }
  if ((dnode.i_mode & VFS_S_IFMT) != VFS_S_IFDIR) {
    return kerr_t<size_t>(KError::Inval);
  }
  uint64_t dsize = inode_size_bytes(dnode);
  uint32_t nblocks =
      static_cast<uint32_t>((dsize + block_size_ - 1) / block_size_);
  for (uint32_t lb = 0; lb < nblocks; lb++) {
    ExtentRun run{};
    if (auto st = extent_lookup(dnode, lb, 1, &run); !st)
      return kerr_t<size_t>(st.error());
    if (!run.phys_block) continue;
    if (auto st = read_fs_blocks(run.phys_block, 1, scratch_); !st) {
      return kerr_t<size_t>(st.error());
    }
    uint32_t off = 0;
    while (off + 8 <= block_size_) {
      Ext4DirEntryHead de{};
      memcpy(&de, scratch_ + off, sizeof(de));
      if (!valid_dirent(de, off)) return kerr_t<size_t>(KError::Inval);
      if (de.inode == child && de.name_len > 0) {
        std::string_view nm{reinterpret_cast<char*>(scratch_ + off + 8), de.name_len};
        if (!name_is_dot(nm)) {
          if (de.name_len + 1 > out_len) {
            return kerr_t<size_t>(KError::Nomem);
          }
          memcpy(out, nm.data(), nm.size());
          out[nm.size()] = '\0';
          return nm.size();
        }
      }
      if (off + de.rec_len >= block_size_) {
        break;
      }
      off += de.rec_len;
    }
  }
  return kerr_t<size_t>(KError::NotFound);
}

KResult<size_t> Ext4Fs::read_kernel(FsNodeId id, size_t offset, void* kbuf,
                                    size_t len) const {
  return read_kernel_impl(id, offset, kbuf, len, nullptr);
}

KResult<size_t> Ext4Fs::read_kernel_impl(FsNodeId id, size_t offset, void* kbuf,
                                         size_t len, ReadStats* stats) const {
#ifndef DAVEOS_EXT4_SERVICE
  /* A concurrent remap can invalidate a prefaulted buffer. Fail that
   * copy instead of reentering the filesystem's shared scratch buffers. */
  if (scheduler.current != nullptr && fs_lock_.owner() == scheduler.current) {
    return kerr_t<size_t>(KError::Fault);
  }
#endif
  FsLockScope fs_scope(fs_lock_);
  if (len == 0) {
    return size_t{0};
  }
  Ext4Inode node{};
  if (auto st = read_inode(id, &node); !st) {
    return kerr_t<size_t>(st.error());
  }
  uint32_t type = node.i_mode & VFS_S_IFMT;
  if (type != VFS_S_IFREG && type != VFS_S_IFLNK) {
    return kerr_t<size_t>(KError::Inval);
  }
  auto* dst = static_cast<uint8_t*>(kbuf);
  uint64_t size = inode_size_bytes(node);
  size_t avail = offset < size ? static_cast<size_t>(size - offset) : 0;
  size_t want = len < avail ? len : avail;
  /* The extent loop fills every requested byte, including sparse holes. */
  if (want < len) {
    memset(dst + want, 0, len - want);
  }
  if (want == 0) {
    return len;
  }

  /* Fast symlink. */
  if (type == VFS_S_IFLNK && (node.i_flags & EXT4_EXTENTS_FL) == 0 &&
      node.i_blocks_lo == 0) {
    const char* src = reinterpret_cast<const char*>(node.i_block);
    memcpy(dst, src + offset, want);
    return len;
  }

  const uint32_t bulk_blocks =
      bulk_ != nullptr && block_size_ > 0
          ? static_cast<uint32_t>((bulk_pages_ * page_size) / block_size_)
          : 0;
  size_t done = 0;
  while (done < want) {
    size_t pos = offset + done;
    uint32_t lblock = static_cast<uint32_t>(pos / block_size_);
    uint32_t boff = static_cast<uint32_t>(pos % block_size_);
    size_t remain = want - done;
    uint32_t max_lb = static_cast<uint32_t>(
        (boff + remain + block_size_ - 1) / block_size_);
    if (bulk_blocks > 0 && max_lb > bulk_blocks) {
      max_lb = bulk_blocks;
    }
    if (max_lb == 0) {
      max_lb = 1;
    }
    ExtentRun run{};
    if (auto st = extent_lookup(node, lblock, max_lb, &run); !st) {
      return kerr_t<size_t>(st.error());
    }
    if (run.count == 0) {
      run.count = 1;
    }
    if (run.phys_block == 0) {
      size_t hole =
          static_cast<size_t>(run.count) * block_size_ - boff;
      if (hole > remain) {
        hole = remain;
      }
      memset(dst + done, 0, hole);
      done += hole;
      continue;
    }
    if (run.count > 1 && bulk_ != nullptr) {
      const size_t bytes = static_cast<size_t>(run.count) * block_size_;
      const bool full = boff == 0 && bytes <= remain;
      if (auto st = read_fs_blocks(run.phys_block, run.count,
                                   full ? dst + done : bulk_, stats,
                                   full ? bulk_ : nullptr);
          !st) {
        return kerr_t<size_t>(st.error());
      }
      size_t take = bytes - boff < remain ? bytes - boff : remain;
      if (!full) {
        memcpy(dst + done, bulk_ + boff, take);
      }
      done += take;
      continue;
    }
    auto page = cache_get(run.phys_block, stats);
    if (!page) {
      return kerr_t<size_t>(page.error());
    }
    size_t chunk = block_size_ - boff;
    if (chunk > remain) {
      chunk = remain;
    }
    memcpy(dst + done, *page + boff, chunk);
    done += chunk;
  }
  return len;
}

#ifdef DAVEOS_EXT4_SERVICE
/* A service cannot dereference another process's virtual addresses. Use
 * read_kernel/write_kernel on the daemon's local request/reply buffers. */
KResult<int64_t> Ext4Fs::read(FsNodeId, size_t, uintptr_t, size_t) const {
  return kerr_t<int64_t>(KError::Notsup);
}

KResult<int64_t> Ext4Fs::write(FsNodeId, size_t, uintptr_t, size_t) {
  return kerr_t<int64_t>(KError::Notsup);
}
#else
KResult<int64_t> Ext4Fs::read(FsNodeId id, size_t offset, uintptr_t user_buf,
                              size_t len) const {
  FsLockScope fs_scope(fs_lock_);
  Ext4Inode node{};
  if (auto st = read_inode(id, &node); !st) {
    return kerr_t<int64_t>(st.error());
  }
  if ((node.i_mode & VFS_S_IFMT) != VFS_S_IFREG) {
    return kerr_t<int64_t>(KError::Inval);
  }
  uint64_t size = inode_size_bytes(node);
  if (offset >= size || len == 0) {
    return int64_t{0};
  }
  size_t avail = static_cast<size_t>(size - offset);
  if (len > avail) {
    len = avail;
  }
  const uint32_t bulk_blocks =
      bulk_ != nullptr && block_size_ > 0
          ? static_cast<uint32_t>((bulk_pages_ * PAGE_SIZE) / block_size_)
          : 0;
  size_t done = 0;
  while (done < len) {
    size_t pos = offset + done;
    uint32_t lblock = static_cast<uint32_t>(pos / block_size_);
    uint32_t boff = static_cast<uint32_t>(pos % block_size_);
    size_t remain = len - done;
    uint32_t max_lb = static_cast<uint32_t>(
        (boff + remain + block_size_ - 1) / block_size_);
    if (bulk_blocks > 0 && max_lb > bulk_blocks) {
      max_lb = bulk_blocks;
    }
    if (max_lb == 0) {
      max_lb = 1;
    }
    ExtentRun run{};
    if (auto st = extent_lookup(node, lblock, max_lb, &run); !st) {
      return kerr_t<int64_t>(st.error());
    }
    if (run.count == 0) {
      run.count = 1;
    }
    if (run.phys_block == 0) {
      size_t hole =
          static_cast<size_t>(run.count) * block_size_ - boff;
      if (hole > remain) {
        hole = remain;
      }
      size_t filled = 0;
      while (filled < hole) {
        size_t n = hole - filled;
        if (n > PAGE_SIZE) {
          n = PAGE_SIZE;
        }
        if (!UAccess::copyout(user_buf + done + filled, pmm.zero_page(), n)) {
          return kerr_t<int64_t>(KError::Fault);
        }
        filled += n;
      }
      done += hole;
      continue;
    }
    if (run.count > 1 && bulk_ != nullptr) {
      if (auto st = read_fs_blocks(run.phys_block, run.count, bulk_); !st) {
        return kerr_t<int64_t>(st.error());
      }
      size_t span =
          static_cast<size_t>(run.count) * block_size_ - boff;
      size_t take = span < remain ? span : remain;
      if (!UAccess::copyout(user_buf + done, bulk_ + boff, take)) {
        return kerr_t<int64_t>(KError::Fault);
      }
      done += take;
      continue;
    }
    auto page = cache_get(run.phys_block);
    if (!page) {
      return kerr_t<int64_t>(page.error());
    }
    size_t chunk = block_size_ - boff;
    if (chunk > remain) {
      chunk = remain;
    }
    if (!UAccess::copyout(user_buf + done, *page + boff, chunk)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    done += chunk;
  }
  return static_cast<int64_t>(done);
}

KResult<int64_t> Ext4Fs::write(FsNodeId id, size_t offset, uintptr_t user_buf,
                               size_t len) {
  return write_file(id, offset, user_buf, len, nullptr);
}

KResult<int64_t> Ext4Fs::write_file(FsNodeId id, size_t offset, uintptr_t user_buf,
                                    size_t len, const File* writer) {
  /* The source can be a string literal in an unfaulted RX segment. Do not
   * recurse into read_kernel with fs_lock_ held and scratch_ in use. */
  if (len != 0 && Process::current != nullptr) {
    if (user_buf >= USER_VA_MAX || len > USER_VA_MAX - user_buf) {
      return kerr_t<int64_t>(KError::Fault);
    }
    if (!Process::current->prefault_files(user_buf, user_buf + len)) {
      return kerr_t<int64_t>(KError::Fault);
    }
  }
  FsLockScope fs_scope(fs_lock_);
  JournalScope journal_scope(*this);
  if (const auto* owner = image_writer(id); owner && owner != writer)
    return kerr_t<int64_t>(KError::Busy);
  if (len != 0 && exec_pinned(id)) {
    return kerr_t<int64_t>(KError::Again);
  }
  Ext4Inode node{};
  if (auto st = read_inode(id, &node); !st) {
    return kerr_t<int64_t>(st.error());
  }
  if ((node.i_mode & VFS_S_IFMT) != VFS_S_IFREG) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0) {
    return int64_t{0};
  }
  size_t done = 0;
  while (done < len) {
    size_t pos = offset + done;
    uint32_t lblock = static_cast<uint32_t>(pos / block_size_);
    uint32_t boff = static_cast<uint32_t>(pos % block_size_);
    size_t chunk = block_size_ - boff;
    if (chunk > len - done) {
      chunk = len - done;
    }
    auto phys = extent_get_or_alloc(&node, id, lblock);
    if (!phys) {
      return kerr_t<int64_t>(phys.error());
    }
    if (boff != 0 || chunk != block_size_) {
      if (auto st = read_fs_blocks(*phys, 1, scratch_); !st) {
        return kerr_t<int64_t>(st.error());
      }
    } else {
      memset(scratch_, 0, block_size_);
    }
    if (!UAccess::copyin(scratch_ + boff, user_buf + done, chunk)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    if (auto st = write_fs_blocks(*phys, 1, scratch_); !st) {
      return kerr_t<int64_t>(st.error());
    }
    done += chunk;
  }
  uint64_t end = offset + done;
  if (end > inode_size_bytes(node)) {
    set_inode_size_bytes(&node, end);
  }
  uint32_t sec = 0;
  uint32_t extra = 0;
  encode_time_ns(now_ns(), &sec, &extra);
  node.i_mtime = node.i_ctime = sec;
  if (inode_size_ >= 256) {
    node.i_mtime_extra = node.i_ctime_extra = extra;
  }
  if (auto st = write_inode(id, node); !st) {
    return kerr_t<int64_t>(st.error());
  }
  return static_cast<int64_t>(done);
}
#endif

KResult<size_t> Ext4Fs::write_kernel(FsNodeId id, size_t offset,
                                     const void* kbuf, size_t len) {
  FsLockScope fs_scope(fs_lock_);
  JournalScope journal_scope(*this);
  return write_kernel_locked(id, offset, kbuf, len);
}

KResult<size_t> Ext4Fs::write_kernel_locked(FsNodeId id, size_t offset,
                                     const void* kbuf, size_t len) {
#ifdef DAVEOS_EXT4_SERVICE
  if (offset > UINT32_MAX || len > UINT32_MAX - offset)
    return kerr_t<size_t>(KError::Inval);
#else
  if (image_writer(id)) return kerr_t<size_t>(KError::Busy);
#endif
  if (len == 0) {
    return size_t{0};
  }
  if (exec_pinned(id)) {
    return kerr_t<size_t>(KError::Again);
  }
  Ext4Inode node{};
  if (auto st = read_inode(id, &node); !st) {
    return kerr_t<size_t>(st.error());
  }
  uint32_t type = node.i_mode & VFS_S_IFMT;
  if (type != VFS_S_IFREG && type != VFS_S_IFLNK) {
    return kerr_t<size_t>(KError::Inval);
  }
  /* Fast symlink rewrite. */
  if (type == VFS_S_IFLNK && offset == 0 && len < EXT4_FAST_SYMLINK_MAX &&
      (node.i_flags & EXT4_EXTENTS_FL) == 0) {
    memset(node.i_block, 0, sizeof(node.i_block));
    memcpy(node.i_block, kbuf, len);
    set_inode_size_bytes(&node, len);
    node.i_blocks_lo = 0;
    uint32_t sec = 0;
    uint32_t extra = 0;
    encode_time_ns(now_ns(), &sec, &extra);
    node.i_mtime = node.i_ctime = sec;
    if (inode_size_ >= 256) {
      node.i_mtime_extra = node.i_ctime_extra = extra;
    }
    if (auto st = write_inode(id, node); !st) {
      return kerr_t<size_t>(st.error());
    }
    return len;
  }
  if (type == VFS_S_IFLNK && (node.i_flags & EXT4_EXTENTS_FL) == 0) {
    init_empty_extents(&node);
  }
  const auto* src = static_cast<const uint8_t*>(kbuf);
  size_t done = 0;
  while (done < len) {
    size_t pos = offset + done;
    uint32_t lblock = static_cast<uint32_t>(pos / block_size_);
    uint32_t boff = static_cast<uint32_t>(pos % block_size_);
    size_t chunk = block_size_ - boff;
    if (chunk > len - done) {
      chunk = len - done;
    }
    auto phys = extent_get_or_alloc(&node, id, lblock);
    if (!phys) {
      return kerr_t<size_t>(phys.error());
    }
    if (boff != 0 || chunk != block_size_) {
      if (auto st = read_fs_blocks(*phys, 1, scratch_); !st) {
        return kerr_t<size_t>(st.error());
      }
    } else {
      memset(scratch_, 0, block_size_);
    }
    memcpy(scratch_ + boff, src + done, chunk);
    if (auto st = write_fs_blocks(*phys, 1, scratch_); !st) {
      return kerr_t<size_t>(st.error());
    }
    done += chunk;
  }
  uint64_t end = offset + done;
  if (end > inode_size_bytes(node)) {
    set_inode_size_bytes(&node, end);
  }
  uint32_t sec = 0;
  uint32_t extra = 0;
  encode_time_ns(now_ns(), &sec, &extra);
  node.i_mtime = node.i_ctime = sec;
  if (inode_size_ >= 256) {
    node.i_mtime_extra = node.i_ctime_extra = extra;
  }
  if (auto st = write_inode(id, node); !st) {
    return kerr_t<size_t>(st.error());
  }
  return done;
}

KResult<int64_t> Ext4Fs::readdir(FsNodeId dir, size_t* offset,
                                 DaveGuestDirEntry* out) const {
  FsLockScope fs_scope(fs_lock_);
  Ext4Inode dnode{};
  if (auto st = read_inode(dir, &dnode); !st) {
    return kerr_t<int64_t>(st.error());
  }
  if ((dnode.i_mode & VFS_S_IFMT) != VFS_S_IFDIR) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (!directory_access(dnode, 4)) return kerr_t<int64_t>(KError::Acces);
  uint64_t dsize = inode_size_bytes(dnode);
  while (*offset < dsize) {
    uint32_t lblock = static_cast<uint32_t>(*offset / block_size_);
    uint32_t boff = static_cast<uint32_t>(*offset % block_size_);
    ExtentRun run{};
    if (auto st = extent_lookup(dnode, lblock, 1, &run); !st)
      return kerr_t<int64_t>(st.error());
    if (!run.phys_block) {
      *offset = static_cast<size_t>(lblock + 1) * block_size_;
      continue;
    }
    if (auto st = read_fs_blocks(run.phys_block, 1, scratch_); !st) {
      return kerr_t<int64_t>(st.error());
    }
    if (boff + 8 > block_size_) {
      *offset = static_cast<size_t>(lblock + 1) * block_size_;
      continue;
    }
    Ext4DirEntryHead de{};
    memcpy(&de, scratch_ + boff, sizeof(de));
    if (!valid_dirent(de, boff)) return kerr_t<int64_t>(KError::Inval);
    *offset += de.rec_len;
    if (de.inode == 0 || de.name_len == 0) {
      continue;
    }
    std::string_view nm{reinterpret_cast<char*>(scratch_ + boff + 8), de.name_len};
    if (name_is_dot(nm)) {
      continue;
    }
    DaveGuestDirEntry entry{};
    memset(&entry, 0, sizeof(entry));
    switch (de.file_type) {
      case EXT4_FT_DIR:
        entry.type = VFS_DT_DIR;
        break;
      case EXT4_FT_REG_FILE:
        entry.type = VFS_DT_REG;
        break;
      case EXT4_FT_CHRDEV:
        entry.type = VFS_DT_CHR;
        break;
      case EXT4_FT_BLKDEV:
        entry.type = VFS_DT_BLK;
        break;
      case EXT4_FT_SYMLINK:
        entry.type = VFS_DT_LNK;
        break;
      default:
        entry.type = VFS_DT_UNKNOWN;
        break;
    }
    size_t n = de.name_len;
    if (n >= VFS_GUEST_DIR_NAME_MAX) {
      n = VFS_GUEST_DIR_NAME_MAX - 1;
    }
    memcpy(entry.name, nm.data(), n);
    entry.name[n] = '\0';
    if (out == nullptr) {
      return kerr_t<int64_t>(KError::Inval);
    }
    *out = entry;
    return int64_t{1};
  }
  return int64_t{0};
}
