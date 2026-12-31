#pragma once

#include "daveos_syscalls.h"
#include "fs.h"
#include "kref.h"
#include "kresult.h"
#include "poll.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

inline constexpr size_t VFS_NAME_MAX = 4096; /* max path length accepted from userland */
inline constexpr size_t VFS_COMP_MAX = 255; /* one path component / filename */
/* Absolute per-process fd table capacity (RLIMIT_NOFILE hard ≤ nr_open ≤ this). */
inline constexpr size_t VFS_MAX_FDS = DAVEOS_NR_OPEN_MAX;

/* Open flags (match DaveCC guest <fcntl.h> Linux octal values). */
inline constexpr int VFS_O_RDONLY = 0;
inline constexpr int VFS_O_WRONLY = 1;
inline constexpr int VFS_O_RDWR = 2;
inline constexpr int VFS_O_ACCMODE = 3;
inline constexpr int VFS_O_CREAT = 00000100;
inline constexpr int VFS_O_EXCL = 00000200;
inline constexpr int VFS_O_NOCTTY = 00000400;
inline constexpr int VFS_O_TRUNC = 00001000;
inline constexpr int VFS_O_APPEND = 00002000;
inline constexpr int VFS_O_NONBLOCK = 00004000;
inline constexpr int VFS_O_DSYNC = 00010000; /* data sync on write */
inline constexpr int VFS_O_ASYNC = 00020000; /* FASYNC / O_ASYNC — SIGIO on readiness */
inline constexpr int VFS_O_DIRECTORY = 00040000; /* Linux aarch64 value */
inline constexpr int VFS_O_NOFOLLOW = 00100000; /* Linux aarch64 value */
inline constexpr int VFS_O_SYNC = 04010000; /* Linux O_SYNC: includes O_DSYNC */
inline constexpr int VFS_O_RSYNC = VFS_O_SYNC;
inline constexpr int VFS_O_PATH = 010000000;

/* Max bytes when reading a disk regular file into the kernel (exec / DynLoad).
 * Ramfs regular files grow until free RAM is exhausted (no fixed ceiling). */
inline constexpr size_t VFS_DISK_FILE_MAX = 256u * 1024u * 1024u;
/* Streamed exec may map a larger file without slurping it into the heap. */
inline constexpr size_t VFS_DISK_EXEC_MAX = 512u * 1024u * 1024u;

/*
 * Legacy ABI marker (-4096) when a pipe read/write must sched_block_switch.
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
  Fifo = 6,    /* named pipe (mkfifo); bytes live in a Pipe while open */
};

class FifoState;

class UnixListen;
class UnixSock;
class MountNamespace;

inline constexpr VnodeKind VNODE_REG = VnodeKind::Reg;
inline constexpr VnodeKind VNODE_CONSOLE = VnodeKind::Console;
inline constexpr VnodeKind VNODE_DIR = VnodeKind::Dir;
inline constexpr VnodeKind VNODE_SYMLINK = VnodeKind::Symlink;
inline constexpr unsigned VFS_SYMLINK_MAX = 40; /* max follow depth */

/* Guest dirent type bits (matches common DT_* values; readdir ignores them). */
inline constexpr uint32_t VFS_DT_UNKNOWN = 0;
inline constexpr uint32_t VFS_DT_FIFO = 1;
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
inline constexpr uint32_t VFS_S_ISUID = 0004000;
inline constexpr uint32_t VFS_S_ISGID = 0002000;
inline constexpr uint32_t VFS_S_ISVTX = 0001000;

/* Well-known device numbers stored in davefs special-file direct[0]. */
inline constexpr uint32_t VFS_RDEV_CONSOLE = 1;
inline constexpr uint32_t VFS_RDEV_RAMDISK = 2;
inline constexpr uint32_t VFS_RDEV_TTY = 3; /* controlling TTY (/dev/tty) */
inline constexpr uint32_t VFS_RDEV_NULL = 4; /* /dev/null */
inline constexpr uint32_t VFS_RDEV_KMSG = 5; /* /dev/kmsg */
/* Pseudo terminals: /dev/ptmx is the master; /dev/pts/N is slave N. */
inline constexpr uint32_t VFS_RDEV_PTMX = 6;
/* Whole virtio disk when it is not the RamDisk root. */
inline constexpr uint32_t VFS_RDEV_VDA = 7;
/* /dev/vda1..vda4 */
inline constexpr uint32_t VFS_RDEV_VDA_PART_BASE = 8;
/* /dev/ramdisk1..ramdisk4 */
inline constexpr uint32_t VFS_RDEV_RAMDISK_PART_BASE = 12;
/* USB mass-storage (BOT) whole disk and partitions. */
inline constexpr uint32_t VFS_RDEV_SDA = 16;
inline constexpr uint32_t VFS_RDEV_SDA_PART_BASE = 17;
inline constexpr uint32_t VFS_PART_MAX = 4;
/* /dev/dma_heap/system — Linux dma-heap allocator. */
inline constexpr uint32_t VFS_RDEV_DMA_HEAP = 21;
/* /dev/urandom and /dev/random — both non-blocking (Random::fill). */
inline constexpr uint32_t VFS_RDEV_URANDOM = 22;
inline constexpr uint32_t VFS_RDEV_RANDOM = 23;
/* /dev/loop0../dev/loop3 — regular files presented as block devices. */
inline constexpr uint32_t VFS_RDEV_LOOP_BASE = 24;
inline constexpr uint32_t VFS_LOOP_MAX = 4;
/* /dev/input/event0 — see DAVEOS_INPUT_EVENT0_RDEV in input_abi.h (13:64). */
/* /dev/pcm0 — S16LE playback. See pcm_abi.h. */
inline constexpr uint32_t VFS_RDEV_PCM0 = 28;
inline constexpr uint32_t VFS_RDEV_PTS_BASE = 256;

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
  uint16_t uid;
  uint16_t gid;
  uint32_t rdev;
};

class File;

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
  /* Record the directory that named this node. Filesystem lookups mint a
   * fresh vnode, so inotify needs the parent and the link name. */
  void bind_parent(Vnode* parent, std::string_view name);
  [[nodiscard]] uint32_t mode() const { return mode_; }
  [[nodiscard]] uint32_t rdev() const { return rdev_; }
  [[nodiscard]] FifoState* fifo() const { return fifo_.get(); }
  void set_rdev(uint32_t rdev) { rdev_ = rdev; }
  [[nodiscard]] uint64_t nlink() const { return nlink_; }
  /* Non-zero => node on |fs_| (see fs.h). */
  [[nodiscard]] FsNodeId fs_id() const { return fs_id_; }
  [[nodiscard]] Filesystem* fs() const { return fs_.get(); }
  void set_fs(Filesystem* fs, FsNodeId id);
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
  void set_owner(uint32_t uid, uint32_t gid, bool set_uid, bool set_gid);
  void set_mtime_ns(int64_t ns);
  void set_atime_ns(int64_t ns);
  void touch();
  void fill_status(struct DaveWireStatus* out) const pre(out != nullptr);
  [[nodiscard]] uint32_t uid() const { return uid_; }
  [[nodiscard]] uint32_t gid() const { return gid_; }

  [[nodiscard]] KStatus truncate();
  [[nodiscard]] bool image_busy() const {
    return image_writer_ || (fs_ && fs_->image_writer(fs_id_));
  }
  [[nodiscard]] KStatus ensure_capacity(size_t n);
  /* Resize regular file to |new_size| (zero-fill if growing). */
  [[nodiscard]] KStatus resize(size_t new_size);
  [[nodiscard]] KResult<int64_t> write_at(size_t offset, uintptr_t user_buf,
                                          size_t len, const File* writer = nullptr);
  [[nodiscard]] KResult<int64_t> read_at(size_t offset, uintptr_t user_buf,
                                         size_t len) const;
  /* Byte length of a regular file (inode size when the vnode is fs-backed). */
  [[nodiscard]] KResult<uint64_t> byte_size() const;
  /* Kernel-buffer I/O for loop devices and other in-kernel readers. */
  [[nodiscard]] KResult<size_t> kernel_read(size_t offset, void* kbuf,
                                            size_t len) const;
  [[nodiscard]] KResult<size_t> kernel_write(size_t offset, const void* kbuf,
                                             size_t len);

  /* Page-backed shared mapping storage (tmpfs MAP_SHARED /dev/shm). */
  [[nodiscard]] bool has_shm_pages() const { return !shm_pages_.empty(); }
  [[nodiscard]] KStatus ensure_shm_pages(size_t byte_len);
  /* Fill the page cache from a block filesystem, then cover |byte_len|. */
  [[nodiscard]] KStatus prepare_shared_pages(size_t byte_len);
  /* Write the page cache back to a block filesystem. Ramfs is already coherent. */
  [[nodiscard]] KStatus sync_shared_pages();
  /* Like ensure_shm_pages but pages are physically contiguous (ChannelView). */
  // Optional physical allocation preference, not a guarantee of DMA reachability.
  [[nodiscard]] KStatus ensure_shm_pages_contiguous(size_t byte_len,
                                                    uintptr_t prefer_below = 0);
  [[nodiscard]] void* shm_page(size_t index) const;
  [[nodiscard]] size_t shm_page_count() const { return shm_pages_.size(); }
  [[nodiscard]] bool shm_pages_contiguous() const;

  /* Anonymous memfd. Seals live on the inode and are shared by every fd. */
  [[nodiscard]] bool is_memfd() const { return memfd_; }
  [[nodiscard]] bool is_secret() const { return secret_; }
  [[nodiscard]] uint32_t seals() const { return seals_; }
  [[nodiscard]] bool denies_shared_write() const;
  [[nodiscard]] bool exec_denied() const;
  void init_memfd(uint32_t seals);
  void init_secret();
  [[nodiscard]] KStatus add_seals(uint32_t bits);

 private:
  Vnode() = default;
  ~Vnode();
  friend class KRefPtr<Vnode>;
  friend class File;
  friend class Filesystem;
  void untrack_live_node();

  // Identity only. The exclusive file pins this vnode and clears the
  // marker on final close, including when the filesystem service dies.
  const File* image_writer_ = nullptr;

  VnodeKind kind_ = VnodeKind::Reg;
  int ref_ = 0;
  uint64_t nlink_ = 0;
  uint32_t mode_ = 0;
  uint32_t uid_ = 0;
  uint32_t gid_ = 0;
  uint32_t rdev_ = 0; /* S_IFCHR / S_IFBLK device number */
  std::unique_ptr<FifoState> fifo_; /* only VnodeKind::Fifo */
  FsNodeId fs_id_ = 0;
  KRefPtr<Filesystem> fs_; /* pins a service proxy across blocking I/O */
  Vnode* live_next_ = nullptr; /* non-owning, serialized by the kernel lock */
  UnixListen* unix_listen_ = nullptr; /* non-owning; stream bind target */
  UnixSock* unix_dgram_ = nullptr;    /* non-owning; dgram bind target */
  int64_t atime_ns_ = 0;
  int64_t mtime_ns_ = 0;
  int64_t ctime_ns_ = 0;
  Vnode* parent_ = nullptr; /* non-owning; null for root / unlinked */
  // Proc descriptor leaves and uncached service nodes can outlive their parent.
  KRefPtr<Vnode> parent_pin_;
  /* Parallel dirent arrays: names_[i] is the link name for nodes_[i]. */
  std::vector<std::string> child_names_;
  std::vector<KRefPtr<Vnode>> child_nodes_;
  std::unique_ptr<uint8_t[]> buf_;
  size_t capacity_ = 0;
  size_t size_ = 0;
  std::string name_;
  uint32_t seals_ = 0;
  bool memfd_ = false;
  bool secret_ = false;
  /* PMM frames for MAP_SHARED (base refs held by this vnode). */
  std::vector<void*> shm_pages_;
};

static_assert(IntrusiveRefCounted<Vnode>);
static_assert(KernelObject<Vnode>);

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
   * only when |follow| is true. On failure |error| distinguishes a missing
   * name from a failed writable-service RPC. For a missing final service
   * component, |leaf_parent| pins the directory for O_CREAT.
   */
  [[nodiscard]] KRefPtr<Vnode> lookup(std::string_view path,
                                      Vnode* cwd = nullptr,
                                      bool follow = true,
                                      KRefPtr<Vnode>* leaf_parent = nullptr,
                                      KError* error = nullptr) const;
  /* Flush the root filesystem's backing device. */
  [[nodiscard]] KStatus sync() const;

  /* Create an empty regular file at |path| (parent dirs must exist).
   * |mode| is the permission bits (the type bits come from the file). */
  [[nodiscard]] KResult<KRefPtr<Vnode>> create_file(std::string_view path,
                                                    Vnode* cwd = nullptr,
                                                    uint32_t mode = 0644,
                                                    uint64_t open_access = 0);
  /* Create an empty directory at |path|. |mode| is the permission bits. */
  [[nodiscard]] KStatus mkdir(std::string_view path, Vnode* cwd = nullptr,
                              uint32_t mode = 0755);
  /* Create a FIFO (named pipe) at |path|. |mode| is the permission bits. */
  [[nodiscard]] KStatus mkfifo(std::string_view path, Vnode* cwd,
                               uint32_t mode);
  /* Create a FIFO, character, or block node. |mode| includes the type bits.
   * |rdev| is the device number for S_IFCHR and S_IFBLK. */
  [[nodiscard]] KStatus mknod(std::string_view path, Vnode* cwd, uint32_t mode,
                              uint32_t rdev);
  /* Create a symlink at |link| pointing at |target|. */
  [[nodiscard]] KStatus symlink(std::string_view target, std::string_view link,
                                Vnode* cwd = nullptr);
  /* Hard-link |target| at |link| (regular files only). */
  [[nodiscard]] KStatus hardlink(std::string_view target, std::string_view link,
                                 Vnode* cwd = nullptr);
  /* Each name resolves from its own base (linkat with two directory fds). */
  [[nodiscard]] KStatus hardlink(std::string_view target, Vnode* target_base,
                                 std::string_view link, Vnode* link_base);
  /* Copy symlink target into |buf|; returns byte count (no trailing NUL). */
  [[nodiscard]] KResult<int64_t> readlink(std::string_view path,
                                          uintptr_t buf_uaddr, size_t buflen,
                                          Vnode* cwd = nullptr) const;
  /* Writable services check AT_REMOVEDIR under the mount's namespace lock.
   * Drop any temporary lookup vnode first: live last links return EBUSY. */
  [[nodiscard]] KStatus unlink(std::string_view path, Vnode* cwd = nullptr,
                               bool directory = false);
  /* Move/rename |from| to |to| on the same filesystem. */
  [[nodiscard]] KStatus rename(std::string_view from, std::string_view to,
                               Vnode* cwd = nullptr);
  /* Each name resolves from its own base (renameat with two directory fds). */
  [[nodiscard]] KStatus rename(std::string_view from, Vnode* from_base,
                               std::string_view to, Vnode* to_base);
  /* Fill DaveWireStatus for |path|; |follow| controls the final component. */
  [[nodiscard]] KStatus status(std::string_view path, bool follow,
                               DaveWireStatus* out, Vnode* cwd = nullptr) const
      pre(out != nullptr);
  [[nodiscard]] KStatus set_permissions(std::string_view path, uint32_t mode,
                                        bool follow, Vnode* cwd = nullptr);
  /* |uid|/|gid| of UINT32_MAX means "leave unchanged". */
  [[nodiscard]] KStatus set_owner(std::string_view path, uint32_t uid,
                                  uint32_t gid, bool follow,
                                  Vnode* cwd = nullptr);
  [[nodiscard]] KStatus set_mtime_ns(std::string_view path, int64_t ns,
                                     Vnode* cwd = nullptr);

  /* Write absolute path of |dir| into |buf| (NUL-terminated). */
  [[nodiscard]] KStatus format_path(Vnode* dir, char* buf, size_t buflen) const
      pre(dir != nullptr)
      pre(buf != nullptr)
      pre(buflen > 0);

  /* Resolve all symlinks, including the leaf. If requested, return the
   * looked-up node even when its absolute name does not fit in buf. */
  [[nodiscard]] KStatus realpath(std::string_view path, Vnode* cwd, char* buf,
                                 size_t buflen,
                                 KRefPtr<Vnode>* resolved = nullptr) const
      pre(buf != nullptr)
      pre(buflen > 0);

  /* Borrow a stable parent for local mutations. Reject all service parents. */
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
  /* Linux /proc/mounts text. Returns bytes written, excluding the NUL. */
  [[nodiscard]] size_t format_mounts(char* buf, size_t buflen) const;
  /* Fill capacity for the filesystem covering |path|. */
  [[nodiscard]] KStatus statfs(std::string_view path, DaveOsStatFs* out,
                               Vnode* cwd = nullptr) const
      pre(out != nullptr);
  /* Copy |from|'s mount table into a new mount namespace. */
  [[nodiscard]] KStatus clone_mounts(MountNamespace* from, MountNamespace* to);
  /* Drop every mount that belongs to |ns|. */
  void drop_mounts(MountNamespace* ns);

 private:
  [[nodiscard]] KRefPtr<Vnode> add(VnodeKind kind, std::string_view name,
                                   const void* data, size_t size);
  [[nodiscard]] KStatus link_child(Vnode* dir, std::string_view name,
                                   KRefPtr<Vnode> child)
      pre(dir != nullptr)
      pre(static_cast<bool>(child));
  /* Pin uncached service parents across namespace operations. */
  [[nodiscard]] KStatus walk_create_parent(std::string_view path, Vnode* cwd,
                                           KRefPtr<Vnode>* parent_out,
                                           std::string_view* name_out) const;
  struct ResolvedLeaf {
    KRefPtr<Vnode> parent;
    std::string name;
  };
  [[nodiscard]] KRefPtr<Vnode> lookup_ex(std::string_view path, Vnode* cwd,
                                         bool follow_last,
                                         unsigned depth,
                                         ResolvedLeaf* leaf = nullptr,
                                         KError* error = nullptr) const;

  struct Mount {
    Filesystem* fs = nullptr;   /* borrowed from root_vn */
    FsNodeId cover_id = 0;      /* 0 => / or permanent local ramfs attachment */
    Filesystem* cover_fs = nullptr;
    KRefPtr<Vnode> cover_pin;   /* a writable service can recycle inode IDs */
    KRefPtr<Vnode> root_vn;     /* pinned mount-root Dir */
    bool permanent = false;
    bool owns_fs = false;       /* umount also releases the DaveFs volume */
    char source[64]{};          /* device path, "none", or bind source */
    char fstype[16]{};          /* davefs / tmpfs / bind */
    int auto_loop = -1;         /* loop detached on umount when >= 0 */
    MountNamespace* ns = nullptr; /* owning mount namespace; never null after boot */
  };

  [[nodiscard]] KRefPtr<Vnode> vnode_from_fs(
      Filesystem* fs, FsNodeId id, std::string_view name = {},
      Vnode* parent = nullptr, KError* error = nullptr) const;
  [[nodiscard]] KRefPtr<Vnode> pin_fs_dir(Filesystem* fs, FsNodeId id) const;
  [[nodiscard]] const Mount* find_mount_root(const Vnode* vn) const;
  [[nodiscard]] const Mount* find_cover_mount(Filesystem* fs, FsNodeId id,
                                               bool all_namespaces = false) const;
  [[nodiscard]] bool mount_in_current_ns(const Mount& m) const;
  void remove_mount(size_t index);
  [[nodiscard]] FsNodeId fs_dir_id(const Vnode* vn) const;
  [[nodiscard]] Filesystem* fs_of(const Vnode* vn) const;
  [[nodiscard]] KStatus ensure_dir(Filesystem& fs, FsNodeId parent,
                                   const char* name,
                                   FsNodeId* out_id = nullptr);
  [[nodiscard]] KStatus ensure_special(Filesystem& fs, FsNodeId parent,
                                       const char* name, uint32_t mode,
                                       uint32_t rdev);
  void seed_bin(Filesystem& fs);
  [[nodiscard]] KStatus mount_service_root();
  [[nodiscard]] KStatus setup_service_devices();
  [[nodiscard]] KStatus format_fs_path(Filesystem* fs, FsNodeId id, char* buf,
                                       size_t buflen) const;
  [[nodiscard]] KStatus format_vnode_path(Vnode* dir, char* buf,
                                          size_t buflen) const;
  [[nodiscard]] KStatus add_mount(Filesystem* fs, Filesystem* cover_fs,
                                  FsNodeId cover_id, KRefPtr<Vnode> root_vn,
                                  bool owns_fs, const char* source,
                                  const char* fstype, bool permanent = false);
  [[nodiscard]] bool cwd_under_mount(const Mount& m, Vnode* cwd) const;
  static void copy_cstr(char* dst, size_t dst_len, const char* src);

  KRefPtr<Vnode> root_;
  KRefPtr<Vnode> console_;
  KRefPtr<Vnode> tmp_; /* pinned /tmp (AF_UNIX overlay) */
  std::vector<Mount> mounts_;
  mutable std::vector<KRefPtr<Vnode>> fs_pins_; /* stable Dir overlays */
};

extern Vfs vfs;
