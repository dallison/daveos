#pragma once

#include "fs.h"

class Process;
class Thread;

/*
 * One cgroup hierarchy mounted at /sys/fs/cgroup.
 * Controllers: pids (live-process cap), freezer, and a CPU quota in
 * scheduler ticks. cpu.weight and cpuset wait for more than one CPU.
 * Kernel threads are not members. A process stays in its parent's group
 * across fork and leaves when it becomes a zombie.
 */
namespace CgroupCtl {

void init();
[[nodiscard]] bool attach_root(Process* p);
[[nodiscard]] bool attach_parent(Process* child, const Process* parent);
void leave(Process* p);
[[nodiscard]] bool blocks(const Process* p);
void on_tick(Thread* current);
/* Charge |current|'s cgroup without refilling the period. */
void charge(Thread* current);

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
