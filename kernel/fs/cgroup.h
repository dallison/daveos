#pragma once

#include "fs.h"

#include <stddef.h>
#include <stdint.h>

class File;
class Process;
class Thread;
class Vnode;
struct Cgroup;

/*
 * One cgroup v2 hierarchy mounted at /sys/fs/cgroup.
 * Controllers: cpu, cpuset, io, memory, and pids. They appear on a child
 * after the parent enables them in cgroup.subtree_control. Kernel threads
 * are not members. A process stays in its parent's group across fork and
 * leaves when it becomes a zombie.
 */
namespace CgroupCtl {

void init();
[[nodiscard]] Cgroup* root();
[[nodiscard]] bool attach_root(Process* p);
[[nodiscard]] bool attach_parent(Process* child, const Process* parent);
[[nodiscard]] bool attach_to(Process* p, Cgroup* dest);
void leave(Process* p);
[[nodiscard]] bool blocks(const Process* p);
void on_tick(Thread* current);
/* Charge |current|'s cgroup without refilling the period. */
void charge(Thread* current);

/* Memory controller: committed bytes of |p| moved by |delta|. */
[[nodiscard]] bool mem_allows(const Process* p, size_t add);
void mem_delta(Process* p, int64_t delta);
/* Count an OOM kill of |p| in its cgroup and every ancestor. */
void note_oom_kill(const Process* p);

/* Preserve the originating cgroup across a delegated block transfer. The
 * token is kernel-only and cannot refer to a reused cgroup slot. */
[[nodiscard]] uint64_t io_token(const Process* p);
void note_io(bool write, size_t bytes);
[[nodiscard]] bool io_allows(bool write, size_t bytes);

/* Directory vnode of a cgroup, or null. */
[[nodiscard]] Cgroup* from_vnode(Vnode* vn);
[[nodiscard]] Cgroup* from_file(File* f);

/* "/smoke" or "/" for |p|, relative to its cgroup namespace. */
[[nodiscard]] size_t format_path(const Process* p, char* buf, size_t cap);

}  // namespace CgroupCtl

class CgroupFs : public Filesystem {
 public:
  [[nodiscard]] FsNodeId root_id() const override;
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
  [[nodiscard]] uint32_t inode_mode(FsNodeId id) const override;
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

  /* Boot check. Prints "cgroup ok" or halts. */
  void self_check();
};

extern CgroupFs cgroupfs;
