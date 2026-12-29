#pragma once

#include "fs.h"
#include "kref.h"
#include "kresult.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

/*
 * /proc: meminfo, cpuinfo, modules, kprof (writable "reset"), uptime,
 * loadavg, cmdline, version, stat, mounts, filesystems, self,
 * /proc/sys/kernel (ostype, osrelease, version, hostname, domainname,
 * pid_max, threads-max, printk), per-pid trees (status, comm, stat, cwd, exe,
 * cmdline, environ, maps, fd/, task/<tid>/{status,comm}), and kernel
 * threads as virtual pids above the user range with status/comm/stat.
 * Node ids encode kind + pid/sched_id; fd links use the lookup name.
 */
class Process;
class Namespace;
class Vnode;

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
  [[nodiscard]] KResult<size_t> readlink_at(
      FsNodeId id, std::string_view name, char* buf, size_t cap) const override;
  [[nodiscard]] KResult<int64_t> write(FsNodeId id, size_t offset,
                                       uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<size_t> write_kernel(FsNodeId id, size_t offset,
                                             const void* kbuf,
                                             size_t len) override;
  [[nodiscard]] KResult<int64_t> readdir(FsNodeId dir, size_t* offset,
                                         DaveGuestDirEntry* entry) const override;

  /* Boot check for the global /proc files. Prints "procfs ok" or halts. */
  void self_check();
  /* Smoke check for a kernel-loaded image (cmdline + maps). Halts on failure. */
  void check_process(const Process* p) const;
  /* Smoke check for the first successful exec (exe + maps). */
  void check_exec(const Process* p) const;
  /* True for /proc/PID/ns/<type> magic links. */
  [[nodiscard]] bool is_ns_file(FsNodeId id) const;
  [[nodiscard]] KRefPtr<Namespace> ns_file(FsNodeId id) const;
  // Unlike permanent directory pins, /proc/PID/fd{,info} belongs to a
  // particular task, not to the next process that happens to reuse its PID.
  [[nodiscard]] bool is_fd_dir(FsNodeId id) const;
  [[nodiscard]] Vnode* pin_fd_dir(FsNodeId id);
  void retire_fd_dirs(Process& p);
  [[nodiscard]] bool is_fd_link(FsNodeId id) const;
  [[nodiscard]] KStatus fd_status(const Vnode& link, DaveWireStatus* out) const;
  [[nodiscard]] bool is_fdinfo(FsNodeId id) const;
  [[nodiscard]] KResult<int64_t> read_fdinfo(const Vnode& node, size_t offset,
                                            uintptr_t user_buf, size_t len) const;
};

extern ProcFs procfs;
