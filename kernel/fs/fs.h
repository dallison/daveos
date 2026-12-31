#pragma once

#include "kref.h"
#include "kresult.h"

#include <cstdint>
#include <string_view>

struct DaveGuestDirEntry;
struct DaveOsStatFs;
struct DaveWireStatus;
class File;
class Mutex;
class Vnode;

/* Opaque per-filesystem node id (0 = invalid). */
using FsNodeId = uint32_t;

/* FsMutation.op, shared by the service proxy and ext4d. */
enum class FsMutationOp : uint32_t {
  Unlink = 1,
  Hardlink = 2,
  Symlink = 3,
  Rename = 4,
  SetOwner = 5,
  SetTimes = 6,
};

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
  [[nodiscard]] bool service_writable() const { return namespace_lock_ != nullptr; }
  [[nodiscard]] Mutex* service_namespace_lock() const { return namespace_lock_; }
  [[nodiscard]] bool service_node_busy(FsNodeId id) const;
  [[nodiscard]] Vnode* find_service_node(FsNodeId id) const;
  void ref() {
    if (service_backed()) ++service_refs_;
  }
  void put() {
    if (service_backed() && --service_refs_ == 0) delete this;
  }

  [[nodiscard]] virtual FsNodeId root_id() const = 0;

  struct ReadStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
  };
  // A demand-paged executable must retain both its bytes and its mount
  // through fork, partial unmap and a blocked fault. No RPC on final put.
  class ExecLease {
   public:
    void ref() { ++refs_; }
    void put() {
      if (--refs_ != 0) return;
      auto** link = &fs_->exec_leases_;
      while (*link != this) link = &(*link)->next_;
      *link = next_;
      fs_->put();
      delete this;
    }
    [[nodiscard]] KResult<size_t> read(size_t offset, void* dst, size_t len,
                                       ReadStats* stats) const {
      return fs_->read_text(id_, offset, dst, len, stats);
    }

   private:
    friend class Filesystem;
    Filesystem* fs_ = nullptr;
    FsNodeId id_ = 0;
    size_t refs_ = 1;
    ExecLease* next_ = nullptr;
  };
  [[nodiscard]] virtual KRefPtr<ExecLease> pin_exec(FsNodeId) { return {}; }

  // A loop grant is exclusive by (mount, inode), not by pathname or vnode.
  // Only filesystems independent of loopd can opt in. The grant's File
  // keeps the vnode and its mount alive until the final close.
  [[nodiscard]] virtual KStatus claim_image(Vnode&, const File&) {
    return kerr(KError::Notsup);
  }
  [[nodiscard]] const File* image_writer(FsNodeId id) const;
  void release_image(Vnode& node);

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
  /* One indivisible move, including any replacement. */
  [[nodiscard]] virtual KStatus rename_at(FsNodeId, std::string_view,
                                          FsNodeId, std::string_view) {
    return kerr(KError::Notsup);
  }

  [[nodiscard]] virtual KStatus truncate(FsNodeId id, uint32_t new_size) = 0;
  /* Push durable writes to the backing device. Memory filesystems succeed. */
  [[nodiscard]] virtual KStatus sync() { return kok(); }
  [[nodiscard]] virtual KStatus set_mode(FsNodeId id, uint32_t mode) = 0;
  [[nodiscard]] virtual KStatus set_mtime(FsNodeId id, int64_t mtime_ns) = 0;
  // Builtins cache atime in the vnode. Writable services persist both
  // timestamps in one transaction since separate lookups get fresh vnodes.
  [[nodiscard]] virtual KStatus set_times(FsNodeId id, int64_t, int64_t mtime_ns,
                                         bool, bool change_mtime) {
    return change_mtime ? set_mtime(id, mtime_ns) : kok();
  }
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
  [[nodiscard]] virtual KResult<int64_t> write_file(FsNodeId id, size_t offset,
      uintptr_t user_buf, size_t len, const File*) {
    return write(id, offset, user_buf, len);
  }
  [[nodiscard]] virtual KResult<size_t> write_kernel(FsNodeId id, size_t offset,
                                                     const void* kbuf,
                                                     size_t len) = 0;
  [[nodiscard]] virtual KResult<int64_t> readdir(FsNodeId dir, size_t* offset,
                                                 DaveGuestDirEntry* entry) const = 0;

 protected:
  Filesystem() = default;
  // Call while serialized with writers. List edits are nonblocking under
  // the kernel lock; a writer must check exec_pinned after taking its lock.
  [[nodiscard]] KRefPtr<ExecLease> acquire_exec_lease(FsNodeId id);
  // Called under the same lock as write, truncate and pin_exec.
  [[nodiscard]] KStatus acquire_image(Vnode& node, const File& writer);
  [[nodiscard]] bool has_images() const { return image_count_ != 0; }
  [[nodiscard]] bool has_exec_leases() const { return exec_leases_ != nullptr; }
  [[nodiscard]] bool exec_pinned(FsNodeId id) const {
    for (auto* p = exec_leases_; p; p = p->next_)
      if (p->id_ == id) return true;
    return false;
  }
  [[nodiscard]] virtual KResult<size_t> read_text(FsNodeId id, size_t offset,
                                                 void* dst, size_t len,
                                                 ReadStats*) const {
    return read_kernel(id, offset, dst, len);
  }
  struct ServiceMount {
    Mutex* namespace_lock = nullptr;  // writable proxies only
  };
  explicit Filesystem(ServiceMount mount)
      : service_refs_(1), namespace_lock_(mount.namespace_lock) {}

 private:
  friend class Vnode;
  unsigned service_refs_ = 0;  // serialized by the kernel lock
  Mutex* namespace_lock_ = nullptr;
  Vnode* live_nodes_ = nullptr;  // writable service nodes and builtin ext4 files
  unsigned image_count_ = 0;
  ExecLease* exec_leases_ = nullptr;
};
