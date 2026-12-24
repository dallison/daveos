#pragma once

#include "block.h"
#include "fs.h"
#include "kresult.h"
#include "mutex.h"
#include "vfs.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

/*
 * Read-only SquashFS 4.0. Metadata and file blocks may be stored
 * uncompressed or zlib-wrapped (compressor id 1). Other compressors
 * are rejected at mount.
 */

inline constexpr uint32_t SQUASHFS_MAGIC = 0x73717368u; /* "hsqs" LE */
inline constexpr uint16_t SQUASHFS_MAJOR = 4;
inline constexpr uint16_t SQUASHFS_MINOR = 0;
inline constexpr uint16_t SQUASHFS_COMP_GZIP = 1;
inline constexpr size_t SQUASHFS_METADATA_SIZE = 8192;

struct SquashfsSuper {
  uint32_t magic;
  uint32_t inodes;
  uint32_t mkfs_time;
  uint32_t block_size;
  uint32_t fragments;
  uint16_t compression;
  uint16_t block_log;
  uint16_t flags;
  uint16_t no_ids;
  uint16_t s_major;
  uint16_t s_minor;
  uint64_t root_inode;
  uint64_t bytes_used;
  uint64_t id_table_start;
  uint64_t xattr_id_table_start;
  uint64_t inode_table_start;
  uint64_t directory_table_start;
  uint64_t fragment_table_start;
  uint64_t lookup_table_start;
};

static_assert(sizeof(SquashfsSuper) == 96);

class SquashFs : public Filesystem {
 public:
  [[nodiscard]] static bool probe_super(BlockDevice& dev);
  [[nodiscard]] KStatus mount(BlockDevice& dev);
  void unmount();
  [[nodiscard]] bool mounted() const { return dev_ != nullptr; }

  [[nodiscard]] FsNodeId root_id() const override { return root_ino_; }
  [[nodiscard]] KResult<FsNodeId> lookup_at(
      FsNodeId dir, std::string_view name) const override;
  [[nodiscard]] KStatus mkdir_at(FsNodeId dir, std::string_view name) override;
  [[nodiscard]] KResult<FsNodeId> create_file_at(
      FsNodeId dir, std::string_view name) override;
  [[nodiscard]] KResult<FsNodeId> create_special_at(
      FsNodeId dir, std::string_view name, uint32_t mode,
      uint32_t rdev) override;
  [[nodiscard]] KResult<FsNodeId> create_symlink_at(
      FsNodeId dir, std::string_view name, std::string_view target) override;
  [[nodiscard]] KStatus hardlink_at(FsNodeId dir, std::string_view name,
                                    FsNodeId target) override;
  [[nodiscard]] KStatus unlink_at(FsNodeId dir, std::string_view name) override;
  [[nodiscard]] KStatus truncate(FsNodeId id, uint32_t new_size) override;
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

 private:
  struct Inode {
    uint16_t type = 0;
    uint16_t mode = 0;
    uint16_t uid_idx = 0;
    uint16_t gid_idx = 0;
    uint32_t mtime = 0;
    uint32_t number = 0;
    uint32_t nlink = 1;
    uint32_t rdev = 0;
    uint32_t parent = 0;
    uint32_t dir_block = 0;
    uint32_t dir_size = 0;
    uint16_t dir_offset = 0;
    uint64_t start_block = 0;
    uint64_t file_size = 0;
    uint32_t frag_index = 0xffffffffu;
    uint32_t frag_offset = 0;
    uint64_t blocks_at = 0; /* disk offset of the block-size list */
    uint32_t nblocks = 0;
    uint64_t symlink_at = 0;
    uint32_t symlink_size = 0;
  };

  struct Frag {
    uint64_t start = 0;
    uint32_t size = 0;
  };

  struct RefSlot {
    uint32_t ino = 0;
    uint64_t ref = 0;
  };

  [[nodiscard]] KStatus read_at(uint64_t off, void* dst, size_t n) const;
  [[nodiscard]] KStatus decompress(const uint8_t* src, size_t src_len,
                                   uint8_t* dst, size_t dst_cap,
                                   size_t* out_len, bool uncompressed) const;
  [[nodiscard]] KStatus read_meta_block(uint64_t disk_off, uint8_t* out,
                                        size_t* out_len,
                                        uint64_t* next_off) const;
  [[nodiscard]] KStatus read_meta(uint64_t table_start, uint32_t block,
                                  uint16_t offset, void* dst, size_t n) const;
  [[nodiscard]] KStatus load_ids();
  [[nodiscard]] KStatus load_fragments();
  [[nodiscard]] KStatus parse_inode(uint64_t ref, Inode* out) const;
  [[nodiscard]] KStatus inode_by_id(FsNodeId id, Inode* out) const;
  [[nodiscard]] uint32_t uid_of(uint16_t idx) const;
  [[nodiscard]] uint32_t gid_of(uint16_t idx) const;
  [[nodiscard]] uint32_t vfs_mode(const Inode& in) const;
  [[nodiscard]] uint32_t dirent_type(uint16_t sq_type) const;
  void remember(uint32_t ino, uint64_t ref) const;
  [[nodiscard]] bool lookup_ref(uint32_t ino, uint64_t* ref) const;
  [[nodiscard]] KStatus find_ref(uint32_t ino, uint64_t* ref) const;
  [[nodiscard]] KStatus read_dir_bytes(const Inode& dir, size_t pos, void* dst,
                                       size_t n) const;
  [[nodiscard]] KStatus cache_dir(const Inode& dir) const;
  void drop_dir_cache() const;
  [[nodiscard]] KStatus walk_dir(const Inode& dir, size_t* cursor,
                                 char* name_out, size_t name_cap,
                                 uint32_t* ino_out, uint16_t* type_out,
                                 uint64_t* ref_out) const;
  [[nodiscard]] KStatus read_file_bytes(const Inode& in, size_t offset,
                                        void* dst, size_t len,
                                        size_t* done) const;
  [[nodiscard]] KStatus read_data_block(uint64_t disk_off, uint32_t packed,
                                        uint8_t* dst, size_t want) const;

  mutable Mutex fs_lock_{};
  BlockDevice* dev_ = nullptr;
  SquashfsSuper sb_{};
  FsNodeId root_ino_ = 0;
  uint64_t root_ref_ = 0;
  uint32_t* ids_ = nullptr;
  Frag* frags_ = nullptr;
  mutable RefSlot* refs_ = nullptr;
  size_t ref_slots_ = 0;
  uint8_t* meta_ = nullptr;
  uint8_t* data_ = nullptr;
  uint8_t* packed_ = nullptr;
  uint8_t* bounce_ = nullptr;
  mutable bool meta_cache_valid_ = false;
  mutable uint64_t meta_cache_off_ = 0;
  mutable uint64_t meta_cache_next_ = 0;
  mutable size_t meta_cache_len_ = 0;
  mutable uint8_t* dir_cache_ = nullptr;
  mutable uint32_t dir_cache_ino_ = 0;
  mutable size_t dir_cache_len_ = 0;
  mutable size_t dir_cache_cap_ = 0;
};

extern SquashFs squashfs;
