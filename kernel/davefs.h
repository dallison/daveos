#ifndef DAVEOS_DAVEFS_H_
#define DAVEOS_DAVEFS_H_

#include "block.h"
#include "kresult.h"
#include "vfs.h"

#include <cstdint>
#include <memory>
#include <string_view>

/*
 * Tiny block-backed filesystem (teaching davefs).
 *
 * Layout (512-byte blocks):
 *   0          superblock
 *   1          free-block bitmap
 *   2..inode_end-1  inode table (64-byte inodes, 8 per block)
 *   inode_end..    data blocks
 *
 * Directories are files of packed DaveFsDirent records.
 * Files use 10 direct blocks + one single-indirect block (128 ptrs).
 * Directory inodes store parent_ino for ".." resolution.
 */
inline constexpr uint32_t DAVEFS_MAGIC = 0x53464144u; /* 'DAFS' LE */
inline constexpr uint32_t DAVEFS_DIRECT = 10;
inline constexpr uint32_t DAVEFS_INDIRECT_PTRS = BLOCK_SIZE / sizeof(uint32_t);
inline constexpr uint32_t DAVEFS_MAX_FILE_BLOCKS =
    DAVEFS_DIRECT + DAVEFS_INDIRECT_PTRS;
inline constexpr uint32_t DAVEFS_MAX_FILE_SIZE =
    DAVEFS_MAX_FILE_BLOCKS * BLOCK_SIZE;
inline constexpr uint32_t DAVEFS_NAME_MAX = 28;
inline constexpr uint32_t DAVEFS_ROOT_INO = 1;
inline constexpr uint32_t DAVEFS_INODE_SIZE = 64;
inline constexpr uint32_t DAVEFS_INODES_PER_BLOCK = BLOCK_SIZE / DAVEFS_INODE_SIZE;

struct DaveFsSuper {
  uint32_t magic;
  uint32_t nblocks;
  uint32_t ninodes;
  uint32_t inode_start;
  uint32_t data_start;
  uint32_t root_ino;
  uint32_t reserved[10];
};

struct DaveFsInode {
  uint32_t mode; /* 0 = free */
  uint32_t nlink;
  uint32_t size;
  uint32_t mtime_ns_lo;
  uint32_t direct[DAVEFS_DIRECT];
  uint32_t indirect;   /* block of DAVEFS_INDIRECT_PTRS data-block numbers */
  uint32_t parent_ino; /* for directories; root points at itself */
};

struct DaveFsDirent {
  uint32_t ino; /* 0 = unused */
  char name[DAVEFS_NAME_MAX];
};

static_assert(sizeof(DaveFsSuper) <= BLOCK_SIZE);
static_assert(sizeof(DaveFsInode) == DAVEFS_INODE_SIZE);
static_assert(sizeof(DaveFsDirent) == 32);

class DaveFs {
 public:
  [[nodiscard]] KStatus format(BlockDevice& dev, uint32_t ninodes = 128);
  [[nodiscard]] KStatus mount(BlockDevice& dev);
  void unmount();

  [[nodiscard]] bool mounted() const { return dev_ != nullptr; }
  [[nodiscard]] uint32_t root_ino() const { return DAVEFS_ROOT_INO; }

  [[nodiscard]] KResult<uint32_t> lookup(std::string_view path) const;
  [[nodiscard]] KResult<uint32_t> lookup_at(uint32_t dir_ino,
                                            std::string_view rel) const;
  [[nodiscard]] KStatus mkdir(std::string_view path);
  [[nodiscard]] KResult<uint32_t> create_file(std::string_view path);
  [[nodiscard]] KStatus unlink(std::string_view path);
  [[nodiscard]] KStatus mkdir_at(uint32_t dir_ino, std::string_view name);
  [[nodiscard]] KResult<uint32_t> create_file_at(uint32_t dir_ino,
                                                 std::string_view name);
  [[nodiscard]] KStatus unlink_at(uint32_t dir_ino, std::string_view name);

  [[nodiscard]] KStatus inode_status(uint32_t ino, DaveWireStatus* out) const
      pre(out != nullptr);
  [[nodiscard]] uint32_t inode_mode(uint32_t ino) const;
  [[nodiscard]] KResult<int64_t> read(uint32_t ino, size_t offset,
                                      uintptr_t user_buf, size_t len) const;
  /* Copy up to |len| file bytes into a kernel buffer (zero-pads past EOF). */
  [[nodiscard]] KResult<size_t> read_kernel(uint32_t ino, size_t offset,
                                            void* kbuf, size_t len) const
      pre(kbuf != nullptr || len == 0);
  [[nodiscard]] KResult<int64_t> write(uint32_t ino, size_t offset,
                                       uintptr_t user_buf, size_t len);
  [[nodiscard]] KResult<int64_t> readdir(uint32_t dir_ino, size_t* offset,
                                         uintptr_t entry_uaddr) const
      pre(offset != nullptr);

 private:
  [[nodiscard]] KStatus read_super(DaveFsSuper* sb) const;
  [[nodiscard]] KStatus write_super(const DaveFsSuper& sb);
  [[nodiscard]] KStatus read_inode(uint32_t ino, DaveFsInode* out) const;
  [[nodiscard]] KStatus write_inode(uint32_t ino, const DaveFsInode& in);
  [[nodiscard]] KResult<uint32_t> alloc_block();
  [[nodiscard]] KStatus free_block(uint32_t block);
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
};

extern DaveFs davefs;
extern std::unique_ptr<BlockDevice> g_block_dev;

void block_fs_init();

#endif /* DAVEOS_DAVEFS_H_ */
