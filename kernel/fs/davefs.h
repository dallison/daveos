#pragma once

#include "block.h"
#include "fs.h"
#include "kresult.h"
#include "vfs.h"

#include <cstdint>
#include <memory>
#include <string_view>

/*
 * Block-backed filesystem (davefs).
 *
 * Layout (512-byte blocks):
 *   0                    superblock
 *   1 .. bitmap_blocks   free-block bitmap (1 bit per volume block)
 *   inode_start ..       inode table (64-byte inodes, 8 per block)
 *   data_start ..        data blocks
 *
 * bitmap_blocks = ceil(nblocks / (BLOCK_SIZE * 8)); stored in super.bitmap_blocks
 * (0 on old images means 1). Volume size is limited by uint32_t block counts
 * (~2 TiB at 512-byte blocks).
 *
 * Directories are files of packed DaveFsDirent records.
 * Files use 8 direct + single + double + triple + quadruple indirect
 * (covers the uint32_t size field / volume). Directory inodes store
 * parent_ino for ".." resolution.
 */
inline constexpr uint32_t DAVEFS_MAGIC = 0x32464144u; /* 'DAF2' LE */
inline constexpr uint32_t DAVEFS_DIRECT = 8;
inline constexpr uint32_t DAVEFS_INDIRECT_PTRS = BLOCK_SIZE / sizeof(uint32_t);
inline constexpr uint32_t DAVEFS_MAX_FILE_BLOCKS =
    DAVEFS_DIRECT + DAVEFS_INDIRECT_PTRS +
    DAVEFS_INDIRECT_PTRS * DAVEFS_INDIRECT_PTRS +
    DAVEFS_INDIRECT_PTRS * DAVEFS_INDIRECT_PTRS * DAVEFS_INDIRECT_PTRS +
    DAVEFS_INDIRECT_PTRS * DAVEFS_INDIRECT_PTRS * DAVEFS_INDIRECT_PTRS *
        DAVEFS_INDIRECT_PTRS;
/* DaveFsInode::size is uint32_t; mapping depth covers that and larger volumes. */
inline constexpr uint32_t DAVEFS_MAX_FILE_SIZE = 0xffffffffu;
inline constexpr uint32_t DAVEFS_NAME_MAX = 28;
inline constexpr uint32_t DAVEFS_ROOT_INO = 1;
inline constexpr uint32_t DAVEFS_INODE_SIZE = 64;
inline constexpr uint32_t DAVEFS_INODES_PER_BLOCK = BLOCK_SIZE / DAVEFS_INODE_SIZE;
inline constexpr uint32_t DAVEFS_BITS_PER_BITMAP_BLOCK = BLOCK_SIZE * 8u;

struct DaveFsSuper {
  uint32_t magic;
  uint32_t nblocks;
  uint32_t ninodes;
  uint32_t inode_start;
  uint32_t data_start;
  uint32_t root_ino;
  uint32_t bitmap_blocks; /* 0 ⇒ legacy single bitmap at block 1 */
  uint32_t reserved[9];
};

struct DaveFsInode {
  uint32_t mode; /* 0 = free */
  uint32_t nlink;
  uint32_t size;
  uint32_t mtime_ns_lo;
  uint32_t direct[DAVEFS_DIRECT];
  uint32_t indirect; /* block of DAVEFS_INDIRECT_PTRS data-block numbers */
  /*
   * Directories: parent_ino (root points at itself); triple/quad unused (0).
   * Regular files / symlinks: parent_ino = double-indirect, triple =
   * triple-indirect, quad = quadruple-indirect (0 if unused). Char/block
   * devices: unused (rdev in direct[0]).
   */
  uint32_t parent_ino;
  uint32_t triple;
  uint32_t quad;
};

struct DaveFsDirent {
  uint32_t ino; /* 0 = unused */
  char name[DAVEFS_NAME_MAX];
};

static_assert(sizeof(DaveFsSuper) <= BLOCK_SIZE);
static_assert(sizeof(DaveFsInode) == DAVEFS_INODE_SIZE);
static_assert(sizeof(DaveFsDirent) == 32);

class DaveFs : public Filesystem {
 public:
  /* |ninodes| 0 ⇒ scale with volume size (fits after bitmap + inode table). */
  [[nodiscard]] KStatus format(BlockDevice& dev, uint32_t ninodes = 0);
  [[nodiscard]] KStatus mount(BlockDevice& dev);
  void unmount();
  [[nodiscard]] KStatus sync() override;

  [[nodiscard]] bool mounted() const { return dev_ != nullptr; }

  [[nodiscard]] FsNodeId root_id() const override { return DAVEFS_ROOT_INO; }

  /* Path helpers (multi-component); VFS prefers the single-name *_at APIs. */
  [[nodiscard]] KResult<FsNodeId> lookup(std::string_view path) const;
  [[nodiscard]] KStatus mkdir(std::string_view path);
  [[nodiscard]] KResult<FsNodeId> create_file(std::string_view path);
  [[nodiscard]] KStatus unlink(std::string_view path);

  [[nodiscard]] KResult<FsNodeId> lookup_at(FsNodeId dir,
                                            std::string_view name) const override;
  [[nodiscard]] KStatus mkdir_at(FsNodeId dir, std::string_view name) override;
  [[nodiscard]] KResult<FsNodeId> create_file_at(FsNodeId dir,
                                                 std::string_view name) override;
  [[nodiscard]] KResult<FsNodeId> create_special_at(FsNodeId dir,
                                                    std::string_view name,
                                                    uint32_t mode,
                                                    uint32_t rdev) override;
  [[nodiscard]] KResult<FsNodeId> create_symlink_at(
      FsNodeId dir, std::string_view name, std::string_view target) override;
  [[nodiscard]] KStatus hardlink_at(FsNodeId dir, std::string_view name,
                                    FsNodeId target) override;
  [[nodiscard]] KStatus unlink_at(FsNodeId dir, std::string_view name) override;
  [[nodiscard]] KStatus truncate(FsNodeId id, uint32_t new_size) override;
  [[nodiscard]] KStatus set_mode(FsNodeId id, uint32_t mode) override;
  [[nodiscard]] KStatus set_mtime(FsNodeId id, int64_t mtime_ns) override;

  [[nodiscard]] KStatus inode_status(FsNodeId id,
                                     DaveWireStatus* out) const override;
  [[nodiscard]] KStatus statfs(DaveOsStatFs* out) const override;
  [[nodiscard]] uint32_t inode_mode(FsNodeId id) const override;
  [[nodiscard]] uint32_t inode_rdev(FsNodeId id) const override;
  [[nodiscard]] KResult<size_t> child_name(FsNodeId dir, FsNodeId child,
                                           char* out,
                                           size_t out_len) const override;
  [[nodiscard]] KResult<int64_t> read(FsNodeId id, size_t offset,
                                      uintptr_t user_buf, size_t len) const
      override;
  [[nodiscard]] KResult<size_t> read_kernel(FsNodeId id, size_t offset,
                                            void* kbuf, size_t len) const
      override;
  [[nodiscard]] KResult<int64_t> write(FsNodeId id, size_t offset,
                                       uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<size_t> write_kernel(FsNodeId id, size_t offset,
                                             const void* kbuf,
                                             size_t len) override;
  [[nodiscard]] KResult<int64_t> readdir(FsNodeId dir, size_t* offset,
                                         DaveGuestDirEntry* entry) const override;

 private:
  [[nodiscard]] KStatus read_super(DaveFsSuper* sb) const;
  [[nodiscard]] KStatus write_super(const DaveFsSuper& sb);
  [[nodiscard]] KStatus read_inode(uint32_t ino, DaveFsInode* out) const;
  [[nodiscard]] KStatus write_inode(uint32_t ino, const DaveFsInode& in);
  [[nodiscard]] uint32_t bitmap_blocks() const;
  [[nodiscard]] KResult<uint32_t> alloc_block();
  [[nodiscard]] KStatus free_block(uint32_t block);
  [[nodiscard]] KStatus bitmap_set(uint32_t block, bool used);
  [[nodiscard]] KResult<uint32_t> alloc_inode(uint32_t mode);
  [[nodiscard]] KStatus free_inode_blocks(DaveFsInode* inode);
  [[nodiscard]] KStatus inode_bmap(DaveFsInode* inode, uint32_t file_block,
                                   bool alloc, uint32_t* block_out);
  [[nodiscard]] KStatus walk_parent(std::string_view path, uint32_t* dir_ino,
                                    std::string_view* name) const;
  [[nodiscard]] KResult<uint32_t> dir_lookup(uint32_t dir_ino,
                                             std::string_view name) const;
  [[nodiscard]] KStatus dir_add(uint32_t dir_ino, std::string_view name,
                                uint32_t child_ino);
  [[nodiscard]] KStatus dir_remove(uint32_t dir_ino, std::string_view name);
  [[nodiscard]] KStatus read_block(uint32_t block, uint8_t* buf) const;
  [[nodiscard]] KStatus write_block(uint32_t block, const uint8_t* buf);

  BlockDevice* dev_ = nullptr;
  DaveFsSuper sb_{};
  /* Next free-block search start (GiB volumes: avoid full bitmap rescans). */
  uint32_t free_hint_ = 0;
};

extern DaveFs davefs;     /* primary volume mounted at / */
extern DaveFs davefs_ram; /* side volume; mount via /dev/ramdisk */
extern std::unique_ptr<BlockDevice> g_block_dev; /* root block device */
extern std::unique_ptr<BlockDevice> g_ram_dev;   /* 1 MiB RamDisk (owned) */
/* True when the RamDisk is also the root device (no virtio). */
extern bool g_ramdisk_is_root;
/* QEMU service boot reserves the disk for PID 1's private mount grant. */
extern bool g_service_root_boot;

void block_fs_init();
