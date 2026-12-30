#pragma once

#include "dev/block.h"
#include "fs.h"
#include "kref.h"
#include "kresult.h"
#ifndef DAVEOS_EXT4_SERVICE
#include "mutex.h"
#endif
#include "vfs.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

/*
 * Extent-based ext4 filesystem with a JBD2 journal.
 *
 * Supports 1 KiB / 2 KiB / 4 KiB blocks on mount (4 KiB default on format),
 * 128- or 256-byte inodes with nanosecond extra timestamps, extent trees
 * (inline depth-0 up to 4 extents + depth-1/2 external extent blocks),
 * linear ext4_dir_entry_2 directories with filetype, fast (<60 B) and
 * extent-backed symlinks, char/block device nodes, hard links, and an
 * internal PMM-backed write-through LRU block cache + contiguous extent bulk
 * sector reads.
 */

inline constexpr uint16_t EXT4_SUPER_MAGIC = 0xEF53u;
inline constexpr uint32_t EXT4_SUPERBLOCK_OFFSET = 1024u;
inline constexpr uint32_t EXT4_DEFAULT_BLOCK_SIZE = 4096u;
inline constexpr uint32_t EXT4_MAX_BLOCK_SIZE = 4096u;

inline constexpr uint32_t EXT4_ROOT_INO = 2u;
inline constexpr uint32_t EXT4_LOST_AND_FOUND_INO = 11u;
inline constexpr uint32_t EXT4_DEFAULT_FIRST_INO = 11u;
inline constexpr uint16_t EXT4_GOOD_OLD_INODE_SIZE = 128u;
inline constexpr uint16_t EXT4_DEFAULT_INODE_SIZE = 256u;

inline constexpr uint32_t EXT4_DYNAMIC_REV = 1u;
inline constexpr uint16_t EXT4_VALID_FS = 1u;
inline constexpr uint16_t EXT4_ERRORS_CONTINUE = 1u;

/* Feature flags. */
inline constexpr uint32_t EXT4_FEATURE_COMPAT_HAS_JOURNAL = 0x0004u;
inline constexpr uint32_t EXT4_FEATURE_COMPAT_EXT_ATTR = 0x0008u;
inline constexpr uint32_t EXT4_FEATURE_COMPAT_DIR_INDEX = 0x0020u;
inline constexpr uint32_t EXT4_JOURNAL_INO = 8u;

inline constexpr uint32_t EXT4_FEATURE_INCOMPAT_FILETYPE = 0x0002u;
inline constexpr uint32_t EXT4_FEATURE_INCOMPAT_EXTENTS = 0x0040u;
inline constexpr uint32_t EXT4_FEATURE_INCOMPAT_64BIT = 0x0080u;
inline constexpr uint32_t EXT4_FEATURE_INCOMPAT_FLEX_BG = 0x0200u;

inline constexpr uint32_t EXT4_FEATURE_INCOMPAT_SUPPORTED =
    EXT4_FEATURE_INCOMPAT_FILETYPE | EXT4_FEATURE_INCOMPAT_EXTENTS |
    EXT4_FEATURE_INCOMPAT_64BIT | EXT4_FEATURE_INCOMPAT_FLEX_BG;

inline constexpr uint32_t EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER = 0x0001u;
inline constexpr uint32_t EXT4_FEATURE_RO_COMPAT_LARGE_FILE = 0x0002u;
inline constexpr uint32_t EXT4_FEATURE_RO_COMPAT_HUGE_FILE = 0x0008u;
inline constexpr uint32_t EXT4_FEATURE_RO_COMPAT_DIR_NLINK = 0x0020u;
inline constexpr uint32_t EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE = 0x0040u;

/* Inode flags. */
inline constexpr uint32_t EXT4_EXTENTS_FL = 0x00080000u;

/* Extent header magic and limits. */
inline constexpr uint16_t EXT4_EXT_MAGIC = 0xF30Au;
inline constexpr uint16_t EXT4_INIT_MAX_LEN = 32768u;

/* Directory entry file_type values (EXT4_FT_*). */
inline constexpr uint8_t EXT4_FT_UNKNOWN = 0u;
inline constexpr uint8_t EXT4_FT_REG_FILE = 1u;
inline constexpr uint8_t EXT4_FT_DIR = 2u;
inline constexpr uint8_t EXT4_FT_CHRDEV = 3u;
inline constexpr uint8_t EXT4_FT_BLKDEV = 4u;
inline constexpr uint8_t EXT4_FT_FIFO = 5u;
inline constexpr uint8_t EXT4_FT_SOCK = 6u;
inline constexpr uint8_t EXT4_FT_SYMLINK = 7u;

inline constexpr size_t EXT4_NAME_LEN = 255u;
inline constexpr size_t EXT4_FAST_SYMLINK_MAX = 60u;

struct Ext4SuperBlock {
  uint32_t s_inodes_count;
  uint32_t s_blocks_count_lo;
  uint32_t s_r_blocks_count_lo;
  uint32_t s_free_blocks_count_lo;
  uint32_t s_free_inodes_count;
  uint32_t s_first_data_block;
  uint32_t s_log_block_size;
  uint32_t s_log_cluster_size;
  uint32_t s_blocks_per_group;
  uint32_t s_clusters_per_group;
  uint32_t s_inodes_per_group;
  uint32_t s_mtime;
  uint32_t s_wtime;
  uint16_t s_mnt_count;
  uint16_t s_max_mnt_count;
  uint16_t s_magic;
  uint16_t s_state;
  uint16_t s_errors;
  uint16_t s_minor_rev_level;
  uint32_t s_lastcheck;
  uint32_t s_checkinterval;
  uint32_t s_creator_os;
  uint32_t s_rev_level;
  uint16_t s_def_resuid;
  uint16_t s_def_resgid;
  uint32_t s_first_ino;
  uint16_t s_inode_size;
  uint16_t s_block_group_nr;
  uint32_t s_feature_compat;
  uint32_t s_feature_incompat;
  uint32_t s_feature_ro_compat;
  uint8_t s_uuid[16];
  char s_volume_name[16];
  char s_last_mounted[64];
  uint32_t s_algorithm_usage_bitmap;
  uint8_t s_prealloc_blocks;
  uint8_t s_prealloc_dir_blocks;
  uint16_t s_reserved_gdt_blocks;
  uint8_t s_journal_uuid[16];
  uint32_t s_journal_inum;
  uint32_t s_journal_dev;
  uint32_t s_last_orphan;
  uint32_t s_hash_seed[4];
  uint8_t s_def_hash_version;
  uint8_t s_jnl_backup_type;
  uint16_t s_desc_size;
  uint32_t s_default_mount_opts;
  uint32_t s_first_meta_bg;
  uint32_t s_mkfs_time;
  uint32_t s_jnl_blocks[17];
  uint32_t s_blocks_count_hi;
  uint32_t s_r_blocks_count_hi;
  uint32_t s_free_blocks_count_hi;
  uint16_t s_min_extra_isize;
  uint16_t s_want_extra_isize;
  uint8_t s_reserved_tail[0x400 - 0x160];
};

static_assert(sizeof(Ext4SuperBlock) == 1024);
static_assert(offsetof(Ext4SuperBlock, s_magic) == 0x38);
static_assert(offsetof(Ext4SuperBlock, s_inode_size) == 0x58);
static_assert(offsetof(Ext4SuperBlock, s_feature_incompat) == 0x60);
static_assert(offsetof(Ext4SuperBlock, s_desc_size) == 0xFE);
static_assert(offsetof(Ext4SuperBlock, s_blocks_count_hi) == 0x150);

struct Ext4GroupDesc {
  uint32_t bg_block_bitmap_lo;
  uint32_t bg_inode_bitmap_lo;
  uint32_t bg_inode_table_lo;
  uint16_t bg_free_blocks_count_lo;
  uint16_t bg_free_inodes_count_lo;
  uint16_t bg_used_dirs_count_lo;
  uint16_t bg_flags;
  uint32_t bg_exclude_bitmap_lo;
  uint16_t bg_block_bitmap_csum_lo;
  uint16_t bg_inode_bitmap_csum_lo;
  uint16_t bg_itable_unused_lo;
  uint16_t bg_checksum;
  /* Extended 64-bit group descriptor half (when s_desc_size >= 64). */
  uint32_t bg_block_bitmap_hi;
  uint32_t bg_inode_bitmap_hi;
  uint32_t bg_inode_table_hi;
  uint16_t bg_free_blocks_count_hi;
  uint16_t bg_free_inodes_count_hi;
  uint16_t bg_used_dirs_count_hi;
  uint16_t bg_itable_unused_hi;
  uint32_t bg_exclude_bitmap_hi;
  uint16_t bg_block_bitmap_csum_hi;
  uint16_t bg_inode_bitmap_csum_hi;
  uint32_t bg_reserved;
};

static_assert(sizeof(Ext4GroupDesc) == 64);

struct Ext4Inode {
  uint16_t i_mode;
  uint16_t i_uid;
  uint32_t i_size_lo;
  uint32_t i_atime;
  uint32_t i_ctime;
  uint32_t i_mtime;
  uint32_t i_dtime;
  uint16_t i_gid;
  uint16_t i_links_count;
  uint32_t i_blocks_lo;
  uint32_t i_flags;
  uint32_t i_osd1;
  uint32_t i_block[15];
  uint32_t i_generation;
  uint32_t i_file_acl_lo;
  uint32_t i_size_high;
  uint32_t i_obso_faddr;
  uint16_t i_blocks_high;
  uint16_t i_file_acl_high;
  uint16_t i_uid_high;
  uint16_t i_gid_high;
  uint16_t i_checksum_lo;
  uint16_t i_reserved;
  /* Extra 128-byte ext4 tail (offset 0x80). */
  uint16_t i_extra_isize;
  uint16_t i_checksum_hi;
  uint32_t i_ctime_extra;
  uint32_t i_mtime_extra;
  uint32_t i_atime_extra;
  uint32_t i_crtime;
  uint32_t i_crtime_extra;
  uint32_t i_version_hi;
  uint32_t i_projid;
  uint8_t i_extra_pad[256 - 0xA0];
};

static_assert(sizeof(Ext4Inode) == 256);
static_assert(offsetof(Ext4Inode, i_block) == 0x28);
static_assert(offsetof(Ext4Inode, i_extra_isize) == 0x80);
static_assert(offsetof(Ext4Inode, i_mtime_extra) == 0x88);

struct Ext4ExtentHeader {
  uint16_t eh_magic;
  uint16_t eh_entries;
  uint16_t eh_max;
  uint16_t eh_depth;
  uint32_t eh_generation;
};

struct Ext4Extent {
  uint32_t ee_block;
  uint16_t ee_len;
  uint16_t ee_start_hi;
  uint32_t ee_start_lo;
};

struct Ext4ExtentIdx {
  uint32_t ei_block;
  uint32_t ei_leaf_lo;
  uint16_t ei_leaf_hi;
  uint16_t ei_unused;
};

static_assert(sizeof(Ext4ExtentHeader) == 12);
static_assert(sizeof(Ext4Extent) == 12);
static_assert(sizeof(Ext4ExtentIdx) == 12);

struct Ext4DirEntryHead {
  uint32_t inode;
  uint16_t rec_len;
  uint8_t name_len;
  uint8_t file_type;
};

static_assert(sizeof(Ext4DirEntryHead) == 8);

class Ext4Fs : public Filesystem {
 public:
  [[nodiscard]] static bool probe_super(BlockDevice& dev);

#ifdef DAVEOS_EXT4_SERVICE
  Ext4Fs() = default;
  Ext4Fs(const Ext4Fs&) = delete;
  Ext4Fs& operator=(const Ext4Fs&) = delete;
  ~Ext4Fs() override { unmount(); }

  /* One request at a time per mount. The endpoint supplies initial-namespace
   * IDs, not the daemon's own credentials. */
  void set_caller(uint32_t uid, uint32_t gid) {
    caller_uid_ = uid;
    caller_gid_ = gid;
  }

  // Hold the outer transaction open past the operation's JournalScope.
  // An allocation failure must not checkpoint a bitmap without its inode.
  template <class Op>
  [[nodiscard]] auto transact(Op op) -> decltype(op()) {
    if (io_error_ != KError::Ok) return std::unexpected(io_error_);
    if (!journal_ || txn_open_) return std::unexpected(KError::Inval);
    const auto before = service_super_;
    const auto hint = block_alloc_hint_;
    journal_begin();
    auto result = op();
    if (!result) {
      // No service transaction spills to disk before sync. Discard even
      // unlogged cache edits (e.g. failure allocating a journal page).
      txn_depth_ = txn_n_ = 0;
      txn_open_ = false;
      for (size_t i = 0; i < cache_count_; ++i) cache_[i].valid = false;
      service_super_ = before;
      block_alloc_hint_ = hint;
      return result;
    }
    if (auto st = sync(); !st) return std::unexpected(st.error());
    return result;
  }
#else
  [[nodiscard]] KStatus format(BlockDevice& dev, uint32_t ninodes = 0);
#endif
  /* Cache pages for metadata + file data. Zero disables caching. */
  static constexpr size_t k_default_cache_slots = 128;
  static constexpr size_t k_max_cache_slots = 16384; /* 64 MiB of frames */
  [[nodiscard]] KStatus mount(BlockDevice& dev,
                              size_t cache_slots = k_default_cache_slots);
  void unmount();

  [[nodiscard]] bool mounted() const { return dev_ != nullptr; }
  [[nodiscard]] size_t cache_slots() const { return cache_count_; }
  [[nodiscard]] size_t bulk_pages() const { return bulk_pages_; }
  void cache_counters(uint64_t* hits, uint64_t* misses) const;
  void reset_cache_counters() const;

  /* Per-read file data blocks, excluding inode and extent metadata. */
  struct ReadStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
  };

  /* An open Vnode alone doesn't keep an ext4 inode from being modified
   * or recycled. Hold text stable across faults, fork and partial unmap. */
  class ExecPin {
   public:
    void ref() { ++refs_; }
    void put();
    [[nodiscard]] KResult<size_t> read(size_t offset, void* dst, size_t len,
                                       ReadStats* stats) const {
      return fs_->read_kernel_impl(id_, offset, dst, len, stats);
    }

   private:
    friend class Ext4Fs;
    Ext4Fs* fs_ = nullptr;
    FsNodeId id_ = 0;
    size_t refs_ = 1;
    ExecPin* next_ = nullptr;
  };
  [[nodiscard]] KRefPtr<ExecPin> pin_exec(FsNodeId id);

  /* Filesystem interface (FsNodeId == 1-based ext4 inode number). */
  [[nodiscard]] FsNodeId root_id() const override { return EXT4_ROOT_INO; }
  [[nodiscard]] KResult<FsNodeId> lookup_at(
      FsNodeId dir, std::string_view name) const override;
  [[nodiscard]] KStatus mkdir_at(FsNodeId dir, std::string_view name) override;
  [[nodiscard]] KResult<FsNodeId> create_file_at(
      FsNodeId dir, std::string_view name) override;
  [[nodiscard]] KResult<FsNodeId> create_with_mode(
      FsNodeId dir, std::string_view name, bool directory, uint32_t mode) override;
  [[nodiscard]] KResult<FsNodeId> create_special_at(
      FsNodeId dir, std::string_view name, uint32_t mode,
      uint32_t rdev) override;
  [[nodiscard]] KResult<FsNodeId> create_symlink_at(
      FsNodeId dir, std::string_view name, std::string_view target) override;
  [[nodiscard]] KStatus hardlink_at(FsNodeId dir, std::string_view name,
                                    FsNodeId target) override;
  [[nodiscard]] KStatus unlink_at(FsNodeId dir, std::string_view name) override;
#ifdef DAVEOS_EXT4_SERVICE
  [[nodiscard]] KStatus rename_at(FsNodeId from, std::string_view name,
                                  FsNodeId to, std::string_view new_name) override;
  [[nodiscard]] KStatus set_times(FsNodeId id, int64_t atime_ns, int64_t mtime_ns,
                                 bool change_atime, bool change_mtime) override;
#endif
  [[nodiscard]] KStatus truncate(FsNodeId id, uint32_t new_size) override;
  /* EL0 uses transact() for mutations. Commit or flush failure is sticky
   * until unmount. */
  [[nodiscard]] KStatus sync() override;
  void journal_begin();
  [[nodiscard]] KStatus journal_commit();
  [[nodiscard]] KStatus set_mode(FsNodeId id, uint32_t mode) override;
  [[nodiscard]] KStatus set_mtime(FsNodeId id, int64_t mtime_ns) override;
  [[nodiscard]] KStatus set_owner(FsNodeId id, uint32_t uid, uint32_t gid,
                                  bool set_uid, bool set_gid) override;

  [[nodiscard]] KStatus inode_status(FsNodeId id,
                                     DaveWireStatus* out) const override;
  [[nodiscard]] KStatus statfs(DaveOsStatFs* out) const override;
  [[nodiscard]] uint32_t inode_mode(FsNodeId id) const override;
  [[nodiscard]] uint32_t inode_rdev(FsNodeId id) const override;
  [[nodiscard]] KResult<size_t> child_name(FsNodeId dir, FsNodeId child,
                                           char* out,
                                           size_t out_len) const override;

  [[nodiscard]] KResult<int64_t> read(FsNodeId id, size_t offset,
                                      uintptr_t user_buf,
                                      size_t len) const override;
  [[nodiscard]] KResult<size_t> read_kernel(FsNodeId id, size_t offset,
                                            void* kbuf,
                                            size_t len) const override;
  [[nodiscard]] KResult<int64_t> write(FsNodeId id, size_t offset,
                                       uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<size_t> write_kernel(FsNodeId id, size_t offset,
                                             const void* kbuf,
                                             size_t len) override;
  [[nodiscard]] KResult<int64_t> readdir(FsNodeId dir, size_t* offset,
                                         DaveGuestDirEntry* entry) const override;

  /* Contiguous DMA bounce for multi-block extent reads (16 * 4 KiB). */
  static constexpr size_t k_bulk_pages = 16;

 private:
  [[nodiscard]] KStatus mkdir_impl(FsNodeId dir, std::string_view name,
                                   uint32_t mode, FsNodeId* id);
  struct CacheSlot {
    uint64_t stamp = 0;
    uint8_t* page = nullptr;
    uint32_t block = 0;
    bool valid = false;
  };

  /* Serializes filesystem operations: one lock for the whole filesystem.
   * Public entry points take it (see FsLockScope in ext4.cc). Mutable so the
   * const read paths can take it. */
#ifdef DAVEOS_EXT4_SERVICE
  struct SerialLock {};
  struct FsLockScope {
    explicit FsLockScope(const SerialLock&) {}
  };
  SerialLock fs_lock_{};
  uint32_t caller_uid_ = 0;
  uint32_t caller_gid_ = 0;
  Ext4SuperBlock service_super_{};
  KError io_error_ = KError::Ok;
  uint32_t journal_base_ = 0;
  [[nodiscard]] uint32_t bitmap_block(uint32_t group) const;
  [[nodiscard]] bool data_blocks(uint32_t first, uint32_t count) const;
  [[nodiscard]] bool valid_extents(const Ext4ExtentHeader* eh,
                                   bool root) const;
  [[nodiscard]] bool valid_group(uint32_t group, const Ext4GroupDesc& gd) const;
  [[nodiscard]] KStatus validate_groups() const;
  [[nodiscard]] KStatus validate_replay(uint32_t home, const uint8_t* data) const;
  [[nodiscard]] const uint8_t* staged_block(uint32_t block) const;
  [[nodiscard]] KStatus check_remove(FsNodeId dir, const Ext4Inode& child) const;
  [[nodiscard]] KResult<FsNodeId> directory_parent(FsNodeId dir,
                                                   FsNodeId replace = 0);
  [[nodiscard]] KStatus adjust_subdirs(FsNodeId dir, int delta);
#else
  mutable Mutex fs_lock_{};
#endif
  ExecPin* exec_pins_ = nullptr;
  [[nodiscard]] bool exec_pinned(FsNodeId id) const;

  [[nodiscard]] KResult<size_t> read_kernel_impl(FsNodeId id, size_t offset,
                                                 void* kbuf, size_t len,
                                                 ReadStats* stats) const;

  /* write_kernel body; the caller holds fs_lock_. */
  [[nodiscard]] KResult<size_t> write_kernel_locked(FsNodeId id, size_t offset,
                                                    const void* kbuf,
                                                    size_t len);

  /* Block cache and raw block I/O. */
  void init_cache(size_t want_slots);
  void free_cache();
  /* Return a hit or the replacement slot from the block's LRU set. */
  [[nodiscard]] CacheSlot& cache_slot(uint32_t fs_block) const;
  [[nodiscard]] CacheSlot* cache_find(uint32_t fs_block) const;
  [[nodiscard]] KResult<uint8_t*> cache_get(uint32_t fs_block,
                                            ReadStats* stats = nullptr) const;
  /* Install |src| (block_size_ bytes) into the LRU without a disk read. */
  void cache_put(uint32_t fs_block, const uint8_t* src) const;
  [[nodiscard]] KStatus cache_flush(uint32_t fs_block) const;
  void cache_invalidate(uint32_t fs_block) const;
  /* For a non-DMA destination, stage device reads in |bounce|. Cache
   * hits can always go straight to |dst|. */
  [[nodiscard]] KStatus read_fs_blocks(uint32_t fs_block, uint32_t count,
                                       void* dst, ReadStats* stats = nullptr,
                                       uint8_t* bounce = nullptr) const;
  [[nodiscard]] KStatus write_fs_blocks(uint32_t fs_block, uint32_t count,
                                        const void* src);

  /* Superblock and block-group metadata. */
  [[nodiscard]] KStatus flush_super();
  [[nodiscard]] KStatus read_group_desc(uint32_t group,
                                        Ext4GroupDesc* out) const;
  [[nodiscard]] KStatus write_group_desc(uint32_t group,
                                         const Ext4GroupDesc& gd);

  /* Block and inode allocation. */
  [[nodiscard]] KResult<uint32_t> alloc_block(uint32_t goal_group);
  [[nodiscard]] KStatus free_block(uint32_t fs_block);
  [[nodiscard]] KResult<uint32_t> alloc_inode(uint32_t pref_group, bool is_dir);
  [[nodiscard]] KStatus free_inode(uint32_t ino, bool was_dir);

  /* Inode read/write and timestamps. */
  [[nodiscard]] KStatus read_inode(uint32_t ino, Ext4Inode* out) const;
  [[nodiscard]] KStatus write_inode(uint32_t ino, const Ext4Inode& in);
  static uint64_t inode_size_bytes(const Ext4Inode& in);
  static void set_inode_size_bytes(Ext4Inode* in, uint64_t sz);
  static int64_t decode_time_ns(uint32_t sec, uint32_t extra);
  static void encode_time_ns(int64_t ns, uint32_t* sec_out,
                             uint32_t* extra_out);
  static void init_empty_extents(Ext4Inode* in);

  /* Extent tree lookup, allocation, and truncation. */
  struct ExtentRun {
    uint32_t phys_block = 0; /* 0 = hole / unallocated */
    uint32_t count = 0;      /* contiguous logical blocks with same status */
  };
  [[nodiscard]] KStatus extent_lookup(const Ext4Inode& in, uint32_t lblock,
                                      uint32_t max_blocks,
                                      ExtentRun* out) const;
  [[nodiscard]] KResult<uint32_t> extent_get_or_alloc(Ext4Inode* in,
                                                      uint32_t ino,
                                                      uint32_t lblock);
  [[nodiscard]] KStatus extent_truncate_from(Ext4Inode* in,
                                             uint32_t first_lblock);

  /* Directory operations. */
  [[nodiscard]] bool valid_dirent(const Ext4DirEntryHead& de, uint32_t off) const;
  void init_owner(Ext4Inode& inode) const;
  [[nodiscard]] bool directory_access(const Ext4Inode& dir, unsigned bit) const;
  static uint8_t mode_to_ftype(uint32_t mode);
  [[nodiscard]] KResult<uint32_t> dir_lookup_one(uint32_t dir_ino,
                                                 std::string_view name) const;
  [[nodiscard]] KStatus dir_add_entry(uint32_t dir_ino, uint32_t child_ino,
                                      std::string_view name, uint8_t ftype);
  [[nodiscard]] KStatus dir_remove_entry(uint32_t dir_ino,
                                         std::string_view name,
                                         uint32_t* removed_ino);
  [[nodiscard]] KResult<bool> dir_is_empty(uint32_t dir_ino) const;

  BlockDevice* dev_ = nullptr;
  /* Allocated on mount/format (1024 B); keep Ext4Fs itself small for COMMON. */
  Ext4SuperBlock* sb_ = nullptr;
  uint32_t block_size_ = EXT4_DEFAULT_BLOCK_SIZE;
  uint32_t sectors_per_block_ = EXT4_DEFAULT_BLOCK_SIZE / BLOCK_SIZE;
  uint32_t num_groups_ = 0;
  uint32_t total_blocks_ = 0;
  uint32_t gdt_first_block_ = 1;
  uint16_t desc_size_ = 32;
  uint16_t inode_size_ = EXT4_DEFAULT_INODE_SIZE;
  uint32_t block_alloc_hint_ = 0;

  /* JBD2 journal. Block writes land in the current transaction, then
   * commit writes the journal, checkpoints home blocks, and clears it. */
  static constexpr size_t k_txn_max = 64;
  struct TxnBlock {
    uint32_t home = 0;
    uint8_t* data = nullptr;
  };
  [[nodiscard]] KStatus journal_open();
  void journal_close();
  [[nodiscard]] KStatus journal_replay();
#ifndef DAVEOS_EXT4_SERVICE
  [[nodiscard]] KStatus journal_create();
#endif
  [[nodiscard]] KStatus commit_transaction();
  [[nodiscard]] KStatus journal_map(uint32_t logical, uint32_t* phys) const;
  [[nodiscard]] KStatus journal_read(uint32_t logical, void* dst) const;
  [[nodiscard]] KStatus journal_write(uint32_t logical, const void* src);
  [[nodiscard]] KStatus journal_log_block(uint32_t home, const uint8_t* src);
  [[nodiscard]] KStatus write_fs_blocks_home(uint32_t fs_block, uint32_t count,
                                             const void* src);
  [[nodiscard]] uint32_t journal_next(uint32_t logical) const;

  /* Cache slots + scratch live on PMM so Ext4Fs stays a small BSS object
   * (DaveCC emits COMMON for these globals; a large object overlaps the
   * guest malloc arena and corrupts the freelist). */
  mutable CacheSlot* cache_ = nullptr;
  size_t cache_meta_pages_ = 0;
  size_t cache_count_ = 0;
  mutable uint64_t cache_clock_ = 0;
  mutable uint64_t cache_hits_ = 0;
  mutable uint64_t cache_misses_ = 0;
  mutable uint8_t* scratch_ = nullptr;
  mutable uint8_t* scratch2_ = nullptr;
  /* Physically contiguous bounce for bulk extent DMA (nullptr if unused). */
  mutable uint8_t* bulk_ = nullptr;
  size_t bulk_pages_ = 0;

  bool journal_ = false;
  bool journal_replaying_ = false;
  bool txn_open_ = false;
  int txn_depth_ = 0;
  uint32_t journal_len_ = 0;
  uint32_t journal_seq_ = 1;
  uint32_t journal_head_ = 1;
  int txn_n_ = 0;
  TxnBlock txn_[k_txn_max]{};
  uint8_t* journal_io_ = nullptr;
};

#ifndef DAVEOS_EXT4_SERVICE
extern Ext4Fs ext4fs;
extern Ext4Fs ext4fs_ram;
extern Filesystem* g_root_fs;
extern const char* g_root_fstype;
#endif
