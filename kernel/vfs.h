#pragma once

#include "device.h"
#include "fs.h"
#include "kref.h"
#include "kresult.h"
#include "mutex.h"
#include "poll.h"
#include "poll_wait.h"

#include <cstddef>
#include <cstdint>
#include <inplace_vector>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#define VFS_NAME_MAX 256 /* max path length accepted from userland */
inline constexpr size_t VFS_COMP_MAX = 256; /* one path component / filename */
/* Per-process open-file table bound (matches select FD_SETSIZE). */
inline constexpr size_t VFS_MAX_FDS = DAVEOS_FD_SETSIZE;

/* Default/max pipe ring sizes (bytes). Capacity is chosen at Pipe::create. */
inline constexpr size_t PIPE_CAP_DEFAULT = 512;
inline constexpr size_t PIPE_CAP_MAX = 65536;
/* Legacy alias used by docs / call sites that mean "default capacity". */
#define PIPE_CAP PIPE_CAP_DEFAULT

/* Open flags (match DaveCC guest <fcntl.h> Linux octal values). */
#define VFS_O_RDONLY 0
#define VFS_O_WRONLY 1
#define VFS_O_RDWR 2
#define VFS_O_ACCMODE 3
#define VFS_O_CREAT 00000100
#define VFS_O_EXCL 00000200
#define VFS_O_TRUNC 00001000

/* Max bytes for a mutable ramfs regular file (fits embedded user ELFs). */
inline constexpr size_t VFS_REG_MAX = 262144;

/*
 * Legacy ABI marker (-3) when a pipe read/write must sched_block_switch.
 * Prefer KError::IoBlock / kis_block() inside the kernel.
 */
#define VFS_IO_BLOCK k_io_block_errno

struct DaveWireStatus;

enum class VnodeKind : uint8_t {
  Reg = 0,     /* mutable ramfs regular file */
  Console = 1, /* UART / S_IFCHR */
  Dir = 2,     /* directory */
  Symlink = 3, /* symbolic link; target stored in buf_ */
  Sock = 4,    /* AF_UNIX bind target */
  Block = 5,   /* S_IFBLK device node (discoverable; open minimal) */
};

class UnixListen;
class UnixSock;

inline constexpr VnodeKind VNODE_REG = VnodeKind::Reg;
inline constexpr VnodeKind VNODE_CONSOLE = VnodeKind::Console;
inline constexpr VnodeKind VNODE_DIR = VnodeKind::Dir;
inline constexpr VnodeKind VNODE_SYMLINK = VnodeKind::Symlink;
inline constexpr unsigned VFS_SYMLINK_MAX = 8; /* max follow depth */

struct Thread;
class Process;
class EventFd;
class TimerFd;
class Epoll;
class File;

/* Side-channel capacity for SCM_RIGHTS-style fd passing on pipes. */
inline constexpr size_t PIPE_FD_QUEUE = 8;

/* Ring buffer shared by a pipe's read and write ends. */
class Pipe {
 public:
  [[nodiscard]] static KRefPtr<Pipe> create(
      size_t capacity = PIPE_CAP_DEFAULT)
      pre(capacity > 0)
      pre(capacity <= PIPE_CAP_MAX);

  void ref();
  void put();

  void attach_reader();
  void attach_writer();
  void detach_reader();
  void detach_writer();

  [[nodiscard]] size_t capacity() const { return capacity_; }

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len);
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len);
  [[nodiscard]] uint16_t poll(bool write_end, uint16_t events) const;

  void poll_subscribe(PollWaiter* w) pre(w != nullptr);
  void poll_unsubscribe(PollWaiter* w) pre(w != nullptr);

  /* Pass an open-file description over the pipe (ref taken on success). */
  [[nodiscard]] KStatus send_file(File* file) pre(file != nullptr);
  /* Receive a queued file; caller adopts the returned +1 ref. */
  [[nodiscard]] KResult<File*> recv_file();

 private:
  Pipe() = default;
  ~Pipe();
  friend class KRefPtr<Pipe>;

  /* Ring helpers; caller must hold lock_. */
  [[nodiscard]] KResult<int64_t> copy_out(uintptr_t user_buf, size_t len);
  [[nodiscard]] KResult<int64_t> copy_in(uintptr_t user_buf, size_t len);
  [[nodiscard]] Thread* take_reader_locked(int64_t result);
  [[nodiscard]] Thread* take_writer_locked(int64_t result);
  [[nodiscard]] Thread* take_fd_reader_locked(int64_t result);
  [[nodiscard]] Thread* take_fd_writer_locked(int64_t result);
  void finish_reader(int64_t result);
  void finish_writer(int64_t result);
  void finish_fd_reader(int64_t result);
  void finish_fd_writer(int64_t result);
  void try_complete_reader();
  void try_complete_writer();
  void try_complete_fd_reader();
  void try_complete_fd_writer();
  [[nodiscard]] Thread* try_complete_reader_locked();
  [[nodiscard]] Thread* try_complete_writer_locked(bool* kick_reader);
  void activate_proc(Process* proc);
  void restore_as(Process* saved);
  void drain_fd_queue();
  void wake_pollers();

  mutable Mutex lock_;
  std::unique_ptr<uint8_t[]> buf_;
  size_t capacity_ = 0;
  size_t head_ = 0;
  size_t used_ = 0;
  int nreaders_ = 0;
  int nwriters_ = 0;
  int ref_ = 0;
  PollWaitQueue pollers_;

  Thread* reader_wait_ = nullptr;
  Process* reader_proc_ = nullptr;
  uintptr_t reader_buf_ = 0;
  size_t reader_len_ = 0;

  Thread* writer_wait_ = nullptr;
  Process* writer_proc_ = nullptr;
  uintptr_t writer_buf_ = 0;
  size_t writer_len_ = 0;

  /* Ancillary fd queue (independent of the byte ring). */
  File* fd_q_[PIPE_FD_QUEUE]{};
  size_t fd_head_ = 0;
  size_t fd_used_ = 0;
  File* fd_pending_send_ = nullptr; /* +1 ref while sender blocked */

  Thread* fd_reader_wait_ = nullptr;
  Process* fd_reader_proc_ = nullptr;
  Thread* fd_writer_wait_ = nullptr;
};

static_assert(IntrusiveRefCounted<Pipe>);
static_assert(KernelObject<Pipe>);

/* Inode-like object: named bytes, directory, or the console device. */
class Vnode {
 public:
  /* |name| may be empty only for the filesystem root directory.
   * Oversized |size| fails with an empty KRefPtr (not a contract). */
  [[nodiscard]] static KRefPtr<Vnode> create(VnodeKind kind, std::string_view name,
                                            const void* data, size_t size);

  void ref();
  void put();

  [[nodiscard]] VnodeKind kind() const { return kind_; }
  /* Primary name (first link / last rename); dirents are authoritative. */
  [[nodiscard]] std::string_view name() const { return name_; }
  [[nodiscard]] Vnode* parent() const { return parent_; }
  [[nodiscard]] uint32_t mode() const { return mode_; }
  [[nodiscard]] uint64_t nlink() const { return nlink_; }
  /* Non-zero => node on |fs_| (see fs.h). */
  [[nodiscard]] FsNodeId fs_id() const { return fs_id_; }
  [[nodiscard]] Filesystem* fs() const { return fs_; }
  void set_fs(Filesystem* fs, FsNodeId id) {
    fs_ = fs;
    fs_id_ = id;
  }
  [[nodiscard]] UnixListen* unix_listen() const { return unix_listen_; }
  void set_unix_listen(UnixListen* listen) { unix_listen_ = listen; }
  [[nodiscard]] UnixSock* unix_dgram() const { return unix_dgram_; }
  void set_unix_dgram(UnixSock* sock) { unix_dgram_ = sock; }
  [[nodiscard]] std::span<const uint8_t> bytes() const {
    return {buf_.get(), size_};
  }
  [[nodiscard]] const uint8_t* data() const { return buf_.get(); }
  [[nodiscard]] size_t size() const { return size_; }
  [[nodiscard]] size_t capacity() const { return capacity_; }
  /* Symlink target path (empty if not a symlink). */
  [[nodiscard]] std::string_view target() const;
  [[nodiscard]] bool dir_empty() const;
  [[nodiscard]] size_t child_count() const { return child_nodes_.size(); }
  [[nodiscard]] KRefPtr<Vnode> child_at(size_t i) const;
  [[nodiscard]] std::string_view child_name_at(size_t i) const;

  [[nodiscard]] KRefPtr<Vnode> lookup_child(std::string_view name) const;
  /* Link |node| into this directory under |name| (hard-link friendly). */
  [[nodiscard]] KStatus add_child(std::string_view name, KRefPtr<Vnode> node)
      pre(static_cast<bool>(node))
      pre(kind() == VnodeKind::Dir);
  [[nodiscard]] KStatus remove_child(std::string_view name)
      pre(kind() == VnodeKind::Dir);

  void set_permissions(uint32_t mode);
  void set_mtime_ns(int64_t ns);
  void touch();
  void fill_status(struct DaveWireStatus* out) const pre(out != nullptr);

  void truncate();
  [[nodiscard]] KStatus ensure_capacity(size_t n) pre(n <= VFS_REG_MAX);
  /* Resize regular file to |new_size| (zero-fill if growing). */
  [[nodiscard]] KStatus resize(size_t new_size) pre(new_size <= VFS_REG_MAX);
  [[nodiscard]] KResult<int64_t> write_at(size_t offset, uintptr_t user_buf,
                                          size_t len);
  [[nodiscard]] KResult<int64_t> read_at(size_t offset, uintptr_t user_buf,
                                         size_t len) const;

  /* Page-backed shared mapping storage (tmpfs MAP_SHARED /dev/shm). */
  [[nodiscard]] bool has_shm_pages() const { return !shm_pages_.empty(); }
  [[nodiscard]] KStatus ensure_shm_pages(size_t byte_len);
  [[nodiscard]] void* shm_page(size_t index) const;
  [[nodiscard]] size_t shm_page_count() const { return shm_pages_.size(); }

 private:
  Vnode() = default;
  ~Vnode();
  friend class KRefPtr<Vnode>;

  VnodeKind kind_ = VnodeKind::Reg;
  int ref_ = 0;
  uint64_t nlink_ = 0;
  uint32_t mode_ = 0;
  FsNodeId fs_id_ = 0;
  Filesystem* fs_ = nullptr; /* non-owning; valid when fs_id_ != 0 */
  UnixListen* unix_listen_ = nullptr; /* non-owning; stream bind target */
  UnixSock* unix_dgram_ = nullptr;    /* non-owning; dgram bind target */
  int64_t atime_ns_ = 0;
  int64_t mtime_ns_ = 0;
  int64_t ctime_ns_ = 0;
  Vnode* parent_ = nullptr; /* non-owning; null for root / unlinked */
  /* Parallel dirent arrays: names_[i] is the link name for nodes_[i]. */
  std::vector<std::string> child_names_;
  std::vector<KRefPtr<Vnode>> child_nodes_;
  std::unique_ptr<uint8_t[]> buf_;
  size_t capacity_ = 0;
  size_t size_ = 0;
  std::string name_;
  /* PMM frames for MAP_SHARED (base refs held by this vnode). */
  std::vector<void*> shm_pages_;
};

static_assert(IntrusiveRefCounted<Vnode>);
static_assert(KernelObject<Vnode>);

/* Pipe open-file end as a Device (Pipe itself stays shared/refcounted). */
class PipeDevice : public Device {
 public:
  PipeDevice(KRefPtr<Pipe> pipe, bool write_end) pre(static_cast<bool>(pipe));
  ~PipeDevice() override;

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter* w) override;
  void poll_unsubscribe(PollWaiter* w) override;

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] Pipe* as_pipe() override;
  [[nodiscard]] bool pipe_write_end() const override;

 private:
  KRefPtr<Pipe> pipe_;
  bool write_end_ = false;
};

/*
 * Open-file description (shared across fork until the last close).
 * Path-backed files use Vnode; pipes/sockets/eventfds use Device.
 */
class File {
 public:
  using OpenObject =
      std::variant<std::monostate, KRefPtr<Vnode>, std::unique_ptr<Device>>;

  [[nodiscard]] static KRefPtr<File> open(KRefPtr<Vnode> vnode, int flags)
      pre(static_cast<bool>(vnode));
  /* Console Device backed by the global UART (stdin/out/err, /console). */
  [[nodiscard]] static KRefPtr<File> open_console(int flags);
  [[nodiscard]] static KRefPtr<File> open_pipe(const KRefPtr<Pipe>& pipe,
                                               bool write_end)
      pre(static_cast<bool>(pipe));
  [[nodiscard]] static KRefPtr<File> open_eventfd(std::unique_ptr<EventFd> efd)
      pre(efd != nullptr);
  [[nodiscard]] static KRefPtr<File> open_timerfd(std::unique_ptr<TimerFd> tfd)
      pre(tfd != nullptr);
  [[nodiscard]] static KRefPtr<File> open_epoll(std::unique_ptr<Epoll> ep)
      pre(ep != nullptr);
  [[nodiscard]] static KRefPtr<File> open_unix(std::unique_ptr<UnixSock> sock)
      pre(sock != nullptr);

  void ref();
  void put();

  [[nodiscard]] Device* device() const;
  [[nodiscard]] TimerFd* timerfd() const;
  [[nodiscard]] Epoll* epoll() const;
  [[nodiscard]] Pipe* pipe() const;
  [[nodiscard]] bool pipe_write_end() const;
  [[nodiscard]] Vnode* vnode() const;
  [[nodiscard]] UnixSock* unix_sock() const;

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len);
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len);
  /* Next directory entry into a DaveGuestDirEntry; 0 at end-of-dir. */
  [[nodiscard]] KResult<int64_t> readdir(uintptr_t entry_uaddr);
  [[nodiscard]] KStatus fill_status(struct DaveWireStatus* out) const
      pre(out != nullptr);
  [[nodiscard]] uint16_t poll(uint16_t events) const;

  void poll_subscribe(PollWaiter* w) pre(w != nullptr);
  void poll_unsubscribe(PollWaiter* w) pre(w != nullptr);

 private:
  File() = default;
  ~File();
  friend class KRefPtr<File>;

  OpenObject open_;
  size_t offset_ = 0;
  int flags_ = 0;
  int ref_ = 0;
};

static_assert(IntrusiveRefCounted<File>);
static_assert(KernelObject<File>);

#include "epoll.h"

/* Guest dirent type bits (matches common DT_* values; readdir ignores them). */
inline constexpr uint32_t VFS_DT_UNKNOWN = 0;
inline constexpr uint32_t VFS_DT_CHR = 2;
inline constexpr uint32_t VFS_DT_DIR = 4;
inline constexpr uint32_t VFS_DT_BLK = 6;
inline constexpr uint32_t VFS_DT_REG = 8;
inline constexpr uint32_t VFS_DT_LNK = 10;

/* Linux-style file type bits for DaveWireStatus.mode. */
inline constexpr uint32_t VFS_S_IFMT = 0170000;
inline constexpr uint32_t VFS_S_IFIFO = 0010000;
inline constexpr uint32_t VFS_S_IFCHR = 0020000;
inline constexpr uint32_t VFS_S_IFDIR = 0040000;
inline constexpr uint32_t VFS_S_IFBLK = 0060000;
inline constexpr uint32_t VFS_S_IFREG = 0100000;
inline constexpr uint32_t VFS_S_IFLNK = 0120000;
inline constexpr uint32_t VFS_S_IFSOCK = 0140000;

/* Well-known device numbers stored in davefs special-file direct[0]. */
inline constexpr uint32_t VFS_RDEV_CONSOLE = 1;
inline constexpr uint32_t VFS_RDEV_RAMDISK = 2;

/* Layout expected by DaveCC libc GuestDirEntry (posix_ipc.c). */
inline constexpr size_t VFS_GUEST_DIR_NAME_MAX = 1024;
struct DaveGuestDirEntry {
  uint32_t type;
  uint32_t reserved;
  char name[VFS_GUEST_DIR_NAME_MAX];
};

/* Layout expected by DaveCC libc DaveWireStatus (posix_fs.h). */
struct DaveWireStatus {
  uint64_t device;
  uint64_t inode;
  uint64_t size;
  uint64_t hard_link_count;
  int64_t access_time_ns;
  int64_t modification_time_ns;
  int64_t status_change_time_ns;
  uint32_t mode;
  uint32_t reserved;
};

/*
 * Global ramfs tree. Constructed via init() — boot skips C++ ctors.
 * Relative paths resolve from the caller's cwd (a Dir vnode).
 */
class Vfs {
 public:
  void init();

  [[nodiscard]] KRefPtr<Vnode> root() const { return root_; }
  [[nodiscard]] KRefPtr<Vnode> console() const { return console_; }

  /*
   * Absolute from root, or relative from |cwd| (defaults to root if null).
   * Mid-path symlinks are always followed; the final component is followed
   * only when |follow| is true.
   */
  [[nodiscard]] KRefPtr<Vnode> lookup(std::string_view path,
                                      Vnode* cwd = nullptr,
                                      bool follow = true) const;

  /* Create an empty regular file at |path| (parent dirs must exist). */
  [[nodiscard]] KResult<KRefPtr<Vnode>> create_file(std::string_view path,
                                                    Vnode* cwd = nullptr);
  /* Create an empty directory at |path|. */
  [[nodiscard]] KStatus mkdir(std::string_view path, Vnode* cwd = nullptr);
  /* Create a symlink at |link| pointing at |target|. */
  [[nodiscard]] KStatus symlink(std::string_view target, std::string_view link,
                                Vnode* cwd = nullptr);
  /* Hard-link |target| at |link| (regular files only). */
  [[nodiscard]] KStatus hardlink(std::string_view target, std::string_view link,
                                 Vnode* cwd = nullptr);
  /* Copy symlink target into |buf|; returns byte count (no trailing NUL). */
  [[nodiscard]] KResult<int64_t> readlink(std::string_view path,
                                          uintptr_t buf_uaddr, size_t buflen,
                                          Vnode* cwd = nullptr) const;
  /* Unlink a regular file, symlink, or empty directory. */
  [[nodiscard]] KStatus unlink(std::string_view path, Vnode* cwd = nullptr);
  /* Move/rename |from| to |to| within the ramfs tree. */
  [[nodiscard]] KStatus rename(std::string_view from, std::string_view to,
                               Vnode* cwd = nullptr);
  /* Fill DaveWireStatus for |path|; |follow| controls the final component. */
  [[nodiscard]] KStatus status(std::string_view path, bool follow,
                               DaveWireStatus* out, Vnode* cwd = nullptr) const
      pre(out != nullptr);
  [[nodiscard]] KStatus set_permissions(std::string_view path, uint32_t mode,
                                        bool follow, Vnode* cwd = nullptr);
  [[nodiscard]] KStatus set_mtime_ns(std::string_view path, int64_t ns,
                                     Vnode* cwd = nullptr);

  /* Write absolute path of |dir| into |buf| (NUL-terminated). */
  [[nodiscard]] KStatus format_path(Vnode* dir, char* buf, size_t buflen) const
      pre(dir != nullptr)
      pre(buf != nullptr)
      pre(buflen > 0);

  /* Resolve parent directory and final component of |path|. */
  [[nodiscard]] KStatus walk_parent(std::string_view path, Vnode* cwd,
                                    Vnode** parent_out,
                                    std::string_view* name_out) const
      pre(parent_out != nullptr)
      pre(name_out != nullptr);

  /* Linux-style mount(2)/umount2(2); |data| ignored. MS_BIND => bind mount. */
  [[nodiscard]] KStatus sys_mount(std::string_view source,
                                  std::string_view target,
                                  std::string_view fstype, unsigned long flags,
                                  uintptr_t data, Vnode* cwd = nullptr);
  [[nodiscard]] KStatus sys_umount(std::string_view target, int flags,
                                   Vnode* cwd = nullptr);
  /* Copy up to |max| mount rows into user |buf|; returns count. */
  [[nodiscard]] KResult<int> getmounts(uintptr_t buf_uaddr, int max) const;

 private:
  [[nodiscard]] KRefPtr<Vnode> add(VnodeKind kind, std::string_view name,
                                   const void* data, size_t size);
  [[nodiscard]] KStatus link_child(Vnode* dir, std::string_view name,
                                   KRefPtr<Vnode> child)
      pre(dir != nullptr)
      pre(static_cast<bool>(child));
  [[nodiscard]] KRefPtr<Vnode> lookup_ex(std::string_view path, Vnode* cwd,
                                         bool follow_last,
                                         unsigned depth) const;

  struct Mount {
    Filesystem* fs = nullptr;
    FsNodeId cover_id = 0;      /* 0 => root mount */
    Filesystem* cover_fs = nullptr;
    KRefPtr<Vnode> root_vn;     /* pinned mount-root Dir */
    bool owns_fs = false;       /* umount also releases the DaveFs volume */
    char source[64]{};          /* device path, "none", or bind source */
    char fstype[16]{};          /* davefs / tmpfs / bind */
  };

  [[nodiscard]] KRefPtr<Vnode> vnode_from_fs(Filesystem* fs, FsNodeId id) const;
  [[nodiscard]] KRefPtr<Vnode> pin_fs_dir(Filesystem* fs, FsNodeId id) const;
  [[nodiscard]] const Mount* find_mount_root(const Vnode* vn) const;
  [[nodiscard]] const Mount* find_cover_mount(Filesystem* fs, FsNodeId id) const;
  [[nodiscard]] FsNodeId fs_dir_id(const Vnode* vn) const;
  [[nodiscard]] Filesystem* fs_of(const Vnode* vn) const;
  [[nodiscard]] KStatus ensure_dir(Filesystem& fs, FsNodeId parent,
                                   const char* name,
                                   FsNodeId* out_id = nullptr);
  [[nodiscard]] KStatus ensure_special(Filesystem& fs, FsNodeId parent,
                                       const char* name, uint32_t mode,
                                       uint32_t rdev);
  void seed_bin(Filesystem& fs);
  [[nodiscard]] KStatus format_fs_path(Filesystem* fs, FsNodeId id, char* buf,
                                       size_t buflen) const;
  [[nodiscard]] KStatus format_vnode_path(Vnode* dir, char* buf,
                                          size_t buflen) const;
  [[nodiscard]] KStatus add_mount(Filesystem* fs, Filesystem* cover_fs,
                                  FsNodeId cover_id, KRefPtr<Vnode> root_vn,
                                  bool owns_fs, const char* source,
                                  const char* fstype);
  [[nodiscard]] bool cwd_under_mount(const Mount& m, Vnode* cwd) const;
  static void copy_cstr(char* dst, size_t dst_len, const char* src);

  KRefPtr<Vnode> root_;
  KRefPtr<Vnode> console_;
  KRefPtr<Vnode> tmp_; /* pinned /tmp (AF_UNIX overlay) */
  std::inplace_vector<Mount, 8> mounts_;
  mutable std::vector<KRefPtr<Vnode>> fs_pins_; /* stable Dir overlays */
};

extern Vfs vfs;

/*
 * Per-process file-descriptor table. Stdio (0/1/2) starts on the console.
 */
class FdTable {
 public:
  FdTable() = default;
  ~FdTable() { clear(); }

  FdTable(const FdTable&) = delete;
  FdTable& operator=(const FdTable&) = delete;

  void clear();
  [[nodiscard]] KStatus init_stdio();
  [[nodiscard]] KStatus clone_from(const FdTable& src);

  [[nodiscard]] KResult<int> open(std::string_view path, int flags);
  [[nodiscard]] KStatus mkdir(std::string_view path);
  [[nodiscard]] KStatus symlink(std::string_view target, std::string_view link);
  [[nodiscard]] KStatus hardlink(std::string_view target, std::string_view link);
  [[nodiscard]] KResult<int64_t> readlink(std::string_view path,
                                          uintptr_t buf_uaddr, size_t buflen);
  [[nodiscard]] KStatus unlink(std::string_view path);
  [[nodiscard]] KStatus rename(std::string_view from, std::string_view to);
  [[nodiscard]] KStatus status(std::string_view path, bool follow,
                               uintptr_t status_uaddr);
  [[nodiscard]] KStatus fstatus(int fd, uintptr_t status_uaddr);
  [[nodiscard]] KStatus chmod(std::string_view path, uint32_t mode, bool follow);
  [[nodiscard]] KStatus set_mtime(std::string_view path, int64_t ns);
  [[nodiscard]] KStatus chdir(std::string_view path);
  [[nodiscard]] KStatus getcwd(uintptr_t user_buf, size_t buflen);
  [[nodiscard]] KResult<int> opendir(std::string_view path);
  [[nodiscard]] KResult<int64_t> readdir(int fd, uintptr_t entry_uaddr);
  [[nodiscard]] KStatus closedir(int fd);
  [[nodiscard]] KStatus close(int fd);
  [[nodiscard]] KStatus ftruncate(int fd, int64_t length);
  [[nodiscard]] KResult<int> dup(int oldfd);
  [[nodiscard]] KResult<int> dup2(int oldfd, int newfd);
  [[nodiscard]] Vnode* cwd() const { return cwd_.get(); }
  void set_cwd(KRefPtr<Vnode> dir) pre(static_cast<bool>(dir));
  [[nodiscard]] KResult<int64_t> read(int fd, uintptr_t user_buf, size_t len);
  [[nodiscard]] KResult<int64_t> write(int fd, uintptr_t user_buf, size_t len);
  [[nodiscard]] KStatus pipe(uintptr_t user_fds);
  [[nodiscard]] KResult<int> eventfd(uint64_t initval, uint32_t flags);
  [[nodiscard]] KResult<int> timerfd_create(int clockid, uint32_t flags);
  [[nodiscard]] KStatus timerfd_settime(int fd, int flags,
                                        uintptr_t new_uaddr,
                                        uintptr_t old_uaddr);
  [[nodiscard]] KStatus timerfd_gettime(int fd, uintptr_t curr_uaddr);

  [[nodiscard]] KResult<int> poll(uintptr_t ufds, unsigned nfds,
                                  int timeout_ms);
  [[nodiscard]] KResult<int> select(int nfds, uintptr_t read_uaddr,
                                    uintptr_t write_uaddr,
                                    uintptr_t except_uaddr,
                                    uintptr_t tv_uaddr);
  [[nodiscard]] KResult<int> epoll_create1(uint32_t flags);
  [[nodiscard]] KStatus epoll_ctl(int epfd, int op, int fd,
                                  uintptr_t event_uaddr);
  [[nodiscard]] KResult<int> epoll_wait(int epfd, uintptr_t events_uaddr,
                                        int maxevents, int timeout_ms);

  /* Pass |fd| over a pipe write end; install a new fd from a pipe read end. */
  [[nodiscard]] KStatus sendfd(int pipe_fd, int fd);
  [[nodiscard]] KResult<int> recvfd(int pipe_fd);

  /* Adopt a +1 File ref into a new descriptor (used by pipe fd-passing). */
  [[nodiscard]] KResult<int> adopt_file(File* file) pre(file != nullptr);

  /* Non-owning open-file lookup (null if fd is closed / out of range). */
  [[nodiscard]] File* file(int fd) const { return get(fd); }

  /* AF_UNIX SOCK_STREAM / SOCK_DGRAM. */
  [[nodiscard]] KResult<int> socket(int domain, int type, int protocol);
  [[nodiscard]] KResult<int> socketpair(int domain, int type, int protocol,
                                        uintptr_t fds_uaddr);
  [[nodiscard]] KStatus bind(int fd, uintptr_t addr_uaddr, uint32_t addrlen);
  [[nodiscard]] KStatus listen(int fd, int backlog);
  [[nodiscard]] KResult<int> accept(int fd, uintptr_t addr_uaddr,
                                    uintptr_t addrlen_uaddr);
  [[nodiscard]] KStatus connect(int fd, uintptr_t addr_uaddr, uint32_t addrlen);
  [[nodiscard]] KResult<int64_t> send(int fd, uintptr_t buf, size_t len,
                                      int flags);
  [[nodiscard]] KResult<int64_t> recv(int fd, uintptr_t buf, size_t len,
                                      int flags);
  [[nodiscard]] KResult<int64_t> sendmsg(int fd, uintptr_t msg_uaddr, int flags);
  [[nodiscard]] KResult<int64_t> recvmsg(int fd, uintptr_t msg_uaddr, int flags);
  [[nodiscard]] KStatus shutdown(int fd, int how);
  [[nodiscard]] KStatus getsockopt(int fd, int level, int optname,
                                   uintptr_t optval_uaddr,
                                   uintptr_t optlen_uaddr);
  [[nodiscard]] KStatus setsockopt(int fd, int level, int optname,
                                   uintptr_t optval_uaddr, uint32_t optlen);

 private:
  [[nodiscard]] int alloc_fd();
  [[nodiscard]] File* get(int fd) const;
  [[nodiscard]] int poll_once(DavePollFd* fds, unsigned nfds)
      pre(fds != nullptr || nfds == 0)
      pre(nfds <= DAVEOS_POLL_MAX);

  std::inplace_vector<KRefPtr<File>, VFS_MAX_FDS> fds_;
  KRefPtr<Vnode> cwd_;
};

