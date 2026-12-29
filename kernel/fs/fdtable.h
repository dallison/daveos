#pragma once

#include "file.h"
#include "kref.h"
#include "kresult.h"
#include "poll.h"
#include "vfs.h"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

struct DavePollFd;

/*
 * Per-process file-descriptor table. Smoke demos attach console stdio;
 * interactive boot leaves fds empty so getty can open /dev/console.
 */
class FdTable {
 public:
  FdTable() = default;
  ~FdTable() { clear(); }

  FdTable(const FdTable&) = delete;
  FdTable& operator=(const FdTable&) = delete;

  void clear();
  /* Attach UART console as fds 0/1/2 (smoke demos / legacy). */
  [[nodiscard]] KStatus init_stdio();
  /* cwd=/ only; no stdio — getty opens the console itself. */
  [[nodiscard]] KStatus init_cwd_only();
  [[nodiscard]] KStatus clone_from(const FdTable& src, bool share_fs = false);
  [[nodiscard]] bool fs_shared() const { return fs_ && fs_->refs > 1; }
  [[nodiscard]] KStatus unshare_fs();

  /* Soft RLIMIT_NOFILE: fd numbers must be in [0, nofile_). */
  [[nodiscard]] size_t nofile() const { return nofile_; }
  void set_nofile(size_t n) pre(n > 0) pre(n <= VFS_MAX_FDS);

  [[nodiscard]] KResult<int> open(std::string_view path, int flags,
                                 uint32_t mode = 0666);
  /* open() with relative paths resolved from |start| (a directory). */
  [[nodiscard]] KResult<int> open_at(Vnode* start, std::string_view path,
                                     int flags, uint32_t mode = 0666);
  /* Path operations resolve relative paths from |base| (cwd or a dir fd).
   * |mode| is applied only when the call creates the directory. */
  [[nodiscard]] KStatus mkdir(std::string_view path, Vnode* base,
                              uint32_t mode = 0755);
  [[nodiscard]] KStatus mkfifo(std::string_view path, Vnode* base,
                               uint32_t mode);
  /* |mode| includes S_IFIFO, S_IFCHR, or S_IFBLK. Permission bits are masked
   * by the process umask. */
  [[nodiscard]] KStatus mknod(std::string_view path, Vnode* base,
                              uint32_t mode, uint32_t rdev);
  [[nodiscard]] KStatus symlink(std::string_view target, std::string_view link,
                                Vnode* base);
  [[nodiscard]] KStatus hardlink(std::string_view target, Vnode* target_base,
                                 std::string_view link, Vnode* link_base);
  [[nodiscard]] KResult<int64_t> readlink(std::string_view path,
                                          uintptr_t buf_uaddr, size_t buflen,
                                          Vnode* base);
  [[nodiscard]] KStatus unlink(std::string_view path, Vnode* base);
  [[nodiscard]] KStatus unlinkat(std::string_view path, Vnode* base, int flags);
  [[nodiscard]] KStatus rename(std::string_view from, Vnode* from_base,
                               std::string_view to, Vnode* to_base);
  [[nodiscard]] KStatus status(std::string_view path, bool follow,
                               uintptr_t status_uaddr);
  [[nodiscard]] KStatus status_at(std::string_view path, bool follow,
                                  uintptr_t status_uaddr, Vnode* base,
                                  bool linux_stat = false);
  [[nodiscard]] KStatus fstatus(int fd, uintptr_t status_uaddr,
                                bool linux_stat = false);
  /* statx(2): Linux struct statx (256 bytes) written to |statx_uaddr|. */
  [[nodiscard]] KStatus statx_path(std::string_view path, bool follow,
                                   uintptr_t statx_uaddr);
  [[nodiscard]] KStatus statx_at(std::string_view path, bool follow,
                                 uintptr_t statx_uaddr, Vnode* base);
  [[nodiscard]] KStatus statx_fd(int fd, uintptr_t statx_uaddr);
  [[nodiscard]] KStatus chmod(std::string_view path, uint32_t mode, bool follow,
                              Vnode* base);
  [[nodiscard]] KStatus chown(std::string_view path, uint32_t uid, uint32_t gid,
                              bool follow, Vnode* base);
  [[nodiscard]] KStatus set_mtime(std::string_view path, int64_t ns);
  [[nodiscard]] KStatus fchmod(int fd, uint32_t mode);
  [[nodiscard]] KStatus fchown(int fd, uint32_t uid, uint32_t gid);
  [[nodiscard]] KStatus utimens(std::string_view path, Vnode* base, bool follow,
                                int64_t atime_ns, int64_t mtime_ns,
                                bool set_atime, bool set_mtime);
  [[nodiscard]] KStatus futimens(int fd, int64_t atime_ns, int64_t mtime_ns,
                                 bool set_atime, bool set_mtime);
  [[nodiscard]] KStatus chdir(std::string_view path);
  [[nodiscard]] KStatus fchdir(int fd);
  [[nodiscard]] KStatus getcwd(uintptr_t user_buf, size_t buflen);
  [[nodiscard]] KResult<int> opendir(std::string_view path);
  [[nodiscard]] KResult<int64_t> readdir(int fd, uintptr_t entry_uaddr);
  [[nodiscard]] KResult<int64_t> getdents64(int fd, uintptr_t buf_uaddr,
                                            size_t count);
  [[nodiscard]] KStatus closedir(int fd);
  [[nodiscard]] KStatus close(int fd);
  [[nodiscard]] KStatus ftruncate(int fd, int64_t length);
  [[nodiscard]] KStatus truncate_path(std::string_view path, int64_t length);
  [[nodiscard]] KStatus fsync(int fd);
  [[nodiscard]] KStatus fallocate(int fd, int mode, int64_t offset,
                                  int64_t len);
  [[nodiscard]] KStatus fadvise(int fd, int64_t offset, int64_t len,
                                int advice);
  [[nodiscard]] KResult<int> dup(int oldfd);
  [[nodiscard]] KResult<int> dup2(int oldfd, int newfd);
  [[nodiscard]] KResult<int> dup3(int oldfd, int newfd, int flags);
  [[nodiscard]] Vnode* cwd() const { return fs_ ? fs_->cwd.get() : nullptr; }
  [[nodiscard]] Vnode* root() const { return fs_ ? fs_->root.get() : nullptr; }
  [[nodiscard]] uint32_t umask() const { return fs_ ? fs_->mask : 022; }
  uint32_t set_umask(uint32_t mask);
  [[nodiscard]] KStatus chroot(std::string_view path);
  void set_cwd(KRefPtr<Vnode> dir) pre(static_cast<bool>(dir));
  [[nodiscard]] KResult<int64_t> read(int fd, uintptr_t user_buf, size_t len);
  [[nodiscard]] KResult<int64_t> write(int fd, uintptr_t user_buf, size_t len);
  [[nodiscard]] KResult<int64_t> ioctl(int fd, unsigned long req,
                                       uintptr_t arg);
  [[nodiscard]] KResult<int64_t> lseek(int fd, int64_t offset, int whence);
  /* Absolute canonical path of |path| into user |buf| (NUL-terminated). */
  [[nodiscard]] KStatus realpath(std::string_view path, uintptr_t buf_uaddr,
                                 size_t buflen);
  [[nodiscard]] KStatus pipe(uintptr_t user_fds, int flags = 0);
  /* New read fd subscribed to the same subspace pipe. */
  [[nodiscard]] KResult<int> pipe_reader(int fd);
  /* Next whole message on a subspace pipe, without copying. */
  [[nodiscard]] KResult<int64_t> pipe_msg(int fd, uintptr_t user_msg);
  [[nodiscard]] KResult<int> eventfd(uint64_t initval, uint32_t flags);
  [[nodiscard]] KResult<int> signalfd(int fd, uint64_t mask, uint32_t flags);
  [[nodiscard]] KResult<int> inotify_init1(uint32_t flags);
  [[nodiscard]] KResult<int> inotify_add_watch(int fd, std::string_view path,
                                               uint32_t mask);
  [[nodiscard]] KStatus inotify_rm_watch(int fd, int wd);
  /* Contiguous pinned DMA buffer. Returns an fd, or -errno. */
  [[nodiscard]] KResult<int> pmem_create(size_t size, uint32_t flags);
  [[nodiscard]] KStatus pmem_info(int fd, uintptr_t info_uaddr);
  [[nodiscard]] KStatus pmem_sync(int fd, int op, size_t off, size_t len);
  /* POSIX mqueue. Returns an fd, or -errno. */
  [[nodiscard]] int64_t mq_open(uintptr_t name_uaddr, int oflag, uint32_t mode,
                                uintptr_t attr_uaddr);
  [[nodiscard]] int64_t mq_unlink(uintptr_t name_uaddr);
  [[nodiscard]] int64_t mq_timedsend(int fd, uintptr_t buf, size_t len,
                                     unsigned prio, uintptr_t timeout_uaddr);
  [[nodiscard]] int64_t mq_timedreceive(int fd, uintptr_t buf, size_t len,
                                        uintptr_t prio_uaddr,
                                        uintptr_t timeout_uaddr);
  [[nodiscard]] int64_t mq_getsetattr(int fd, uintptr_t new_uaddr,
                                      uintptr_t old_uaddr);
  [[nodiscard]] int64_t mq_notify(int fd, uintptr_t sev_uaddr);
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
  [[nodiscard]] KResult<int> select_timeout(int nfds, uintptr_t read_uaddr,
                                            uintptr_t write_uaddr,
                                            uintptr_t except_uaddr,
                                            int timeout_ms);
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
  /* Share an already-live File into a new descriptor (bumps ref). */
  [[nodiscard]] KResult<int> share_file(File* file, bool cloexec = false)
      pre(file != nullptr);

  /* Non-owning open-file lookup (null if fd is closed / out of range). */
  [[nodiscard]] File* file(int fd) const { return get(fd); }
  /* Owning lookup: keeps File (and its Device/Pipe/Socket) alive across a
   * blocking syscall even if another thread closes or replaces |fd|. */
  [[nodiscard]] KRefPtr<File> file_ref(int fd) const { return get_ref(fd); }

  /* F_GETFD / F_SETFD (FD_CLOEXEC). Other cmds return Inval. */
  [[nodiscard]] KResult<int> fcntl(int fd, int cmd, int arg);
  /* Close descriptors marked FD_CLOEXEC (execve). */
  void close_cloexec();

  /* AF_UNIX SOCK_STREAM / SOCK_DGRAM. */
  [[nodiscard]] KResult<int> socket(int domain, int type, int protocol);
  [[nodiscard]] KResult<int> socketpair(int domain, int type, int protocol,
                                        uintptr_t fds_uaddr);
  [[nodiscard]] KStatus bind(int fd, uintptr_t addr_uaddr, uint32_t addrlen);
  [[nodiscard]] KStatus getsockname(int fd, uintptr_t addr_uaddr,
                                    uintptr_t addrlen_uaddr);
  [[nodiscard]] KStatus getpeername(int fd, uintptr_t addr_uaddr,
                                    uintptr_t addrlen_uaddr);
  [[nodiscard]] KStatus listen(int fd, int backlog);
  [[nodiscard]] KResult<int> accept(int fd, uintptr_t addr_uaddr,
                                    uintptr_t addrlen_uaddr);
  [[nodiscard]] KResult<int> accept4(int fd, uintptr_t addr_uaddr,
                                     uintptr_t addrlen_uaddr, int flags);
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

  void set_cloexec(int fd, bool on) {
    cloexec_set(static_cast<size_t>(fd), on);
  }

  /* System-wide RLIMIT_NOFILE hard ceiling (/proc/sys/fs/nr_open). */
  [[nodiscard]] static size_t nr_open();
  [[nodiscard]] static KStatus set_nr_open(size_t n);

 private:
  [[nodiscard]] KResult<int> open_fifo(Vnode* vn, int flags);
  [[nodiscard]] int alloc_fd();
  [[nodiscard]] File* get(int fd) const;
  [[nodiscard]] KRefPtr<File> get_ref(int fd) const;
  [[nodiscard]] int poll_once(DavePollFd* fds, unsigned nfds)
      pre(fds != nullptr || nfds == 0);

  void cloexec_ensure(size_t fd);
  [[nodiscard]] bool cloexec_get(size_t fd) const;
  void cloexec_set(size_t fd, bool on);
  void cloexec_clear(size_t fd);
  /* Apply O_NONBLOCK / O_CLOEXEC from creation flags to a new descriptor. */
  void apply_open_flags(int fd, int oflags);
  /* socket() body; |type| already has SOCK_NONBLOCK / SOCK_CLOEXEC removed. */
  [[nodiscard]] KResult<int> socket_create(int domain, int type, int protocol);

  std::vector<KRefPtr<File>> fds_;
  std::vector<uint64_t> cloexec_; /* bit i => FD_CLOEXEC */
  // CLONE_FS shares these independently of the descriptor table. A plain
  // fork copies the values, even if its parent is itself sharing an FsState.
  struct FsState {
    void ref() { ++refs; }
    void put() {
      if (--refs == 0) delete this;
    }
    size_t refs = 1;
    KRefPtr<Vnode> cwd;
    KRefPtr<Vnode> root;
    uint32_t mask = 022;
  };
  KRefPtr<FsState> fs_;
  size_t nofile_ = DAVEOS_NOFILE_SOFT_DEFAULT;
};
