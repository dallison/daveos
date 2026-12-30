#pragma once

#include "kresult.h"

#include <cstdint>
#include <string_view>

struct DaveGuestDirEntry;
struct DaveOsStatFs;
struct DaveWireStatus;

/* Opaque per-filesystem node id (0 = invalid). */
using FsNodeId = uint32_t;

/*
 * Block- or memory-backed filesystem. VFS path walking and File I/O dispatch
 * through this interface; concrete types (davefs, later ext4, …) implement it.
 */
class Filesystem {
 public:
  virtual ~Filesystem() = default;

  /* Only a per-mount service proxy opts in. Builtins and module-owned
   * filesystems are borrowed, even when the mount owns a static volume. */
  [[nodiscard]] bool service_backed() const { return service_refs_ != 0; }
  [[nodiscard]] bool service_writable() const { return service_writable_; }
  void ref() {
    if (service_backed()) ++service_refs_;
  }
  void put() {
    if (service_backed() && --service_refs_ == 0) delete this;
  }

  [[nodiscard]] virtual FsNodeId root_id() const = 0;

  [[nodiscard]] virtual KResult<FsNodeId> lookup_at(
      FsNodeId dir, std::string_view name) const = 0;
  [[nodiscard]] virtual KStatus mkdir_at(FsNodeId dir,
                                         std::string_view name) = 0;
  [[nodiscard]] virtual KResult<FsNodeId> create_file_at(
      FsNodeId dir, std::string_view name) = 0;
  // Writable services must publish the final permissions in the same
  // transaction as the new directory entry. No follow-up chmod RPC.
  [[nodiscard]] virtual KResult<FsNodeId> create_with_mode(
      FsNodeId, std::string_view, bool, uint32_t) {
    return kerr_t<FsNodeId>(KError::Notsup);
  }
  [[nodiscard]] virtual KResult<FsNodeId> create_special_at(
      FsNodeId dir, std::string_view name, uint32_t mode, uint32_t rdev) = 0;
  [[nodiscard]] virtual KResult<FsNodeId> create_symlink_at(
      FsNodeId dir, std::string_view name, std::string_view target) = 0;
  [[nodiscard]] virtual KStatus hardlink_at(FsNodeId dir, std::string_view name,
                                            FsNodeId target) = 0;
  [[nodiscard]] virtual KStatus unlink_at(FsNodeId dir,
                                          std::string_view name) = 0;

  [[nodiscard]] virtual KStatus truncate(FsNodeId id, uint32_t new_size) = 0;
  /* Push durable writes to the backing device. Memory filesystems succeed. */
  [[nodiscard]] virtual KStatus sync() { return kok(); }
  [[nodiscard]] virtual KStatus set_mode(FsNodeId id, uint32_t mode) = 0;
  [[nodiscard]] virtual KStatus set_mtime(FsNodeId id, int64_t mtime_ns) = 0;
  /* Change owner/group. |set_uid|/|set_gid| select which ids to write.
   * Default: unsupported (Inval). */
  [[nodiscard]] virtual KStatus set_owner(FsNodeId id, uint32_t uid,
                                          uint32_t gid, bool set_uid,
                                          bool set_gid) {
    (void)id;
    (void)uid;
    (void)gid;
    (void)set_uid;
    (void)set_gid;
    return kerr(KError::Inval);
  }

  [[nodiscard]] virtual KStatus inode_status(FsNodeId id,
                                             DaveWireStatus* out) const = 0;
  /* Capacity for df(1); default is unsupported. */
  [[nodiscard]] virtual KStatus statfs(DaveOsStatFs* out) const {
    (void)out;
    return kerr(KError::Inval);
  }
  [[nodiscard]] virtual uint32_t inode_mode(FsNodeId id) const = 0;
  [[nodiscard]] virtual uint32_t inode_rdev(FsNodeId id) const {
    (void)id;
    return 0;
  }
  [[nodiscard]] virtual KResult<size_t> child_name(FsNodeId dir, FsNodeId child,
                                                   char* out,
                                                   size_t out_len) const = 0;

  [[nodiscard]] virtual KResult<int64_t> read(FsNodeId id, size_t offset,
                                              uintptr_t user_buf,
                                              size_t len) const = 0;
  [[nodiscard]] virtual KResult<size_t> read_kernel(FsNodeId id, size_t offset,
                                                    void* kbuf,
                                                    size_t len) const = 0;
  /* Synthetic links may need the final path component as well as the id. */
  [[nodiscard]] virtual KResult<size_t> readlink_at(
      FsNodeId id, std::string_view name, char* buf, size_t cap) const;
  [[nodiscard]] virtual KResult<int64_t> write(FsNodeId id, size_t offset,
                                               uintptr_t user_buf,
                                               size_t len) = 0;
  [[nodiscard]] virtual KResult<size_t> write_kernel(FsNodeId id, size_t offset,
                                                     const void* kbuf,
                                                     size_t len) = 0;
  [[nodiscard]] virtual KResult<int64_t> readdir(FsNodeId dir, size_t* offset,
                                                 DaveGuestDirEntry* entry) const = 0;

 protected:
  Filesystem() = default;
  struct ServiceMount {
    bool writable = false;
  };
  explicit Filesystem(ServiceMount mount)
      : service_refs_(1), service_writable_(mount.writable) {}

 private:
  unsigned service_refs_ = 0;  // serialized by the kernel lock
  bool service_writable_ = false;
};
