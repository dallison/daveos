#pragma once

#include "fs.h"
#include "kresult.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

/*
 * /proc: meminfo, cpuinfo, modules, kprof (writable "reset"), self,
 * per-pid trees (status, comm, fd/, task/<tid>/{status,comm}), and kernel
 * threads as virtual pids (10000 + sched_id) with status/comm only. Node
 * ids encode kind + pid/sched_id + fd; content is generated on read.
 */
class ProcFs : public Filesystem {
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
                                         uintptr_t entry_uaddr) const override;
};

extern ProcFs procfs;
