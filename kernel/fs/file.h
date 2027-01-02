#pragma once

#include "device.h"
#include "kref.h"
#include "kresult.h"
#include "pipe.h"
#include "vfs.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <variant>

class EventFd;
class TimerFd;
class Epoll;
struct EpollWatch;
class UnixSock;
class UdpSock;
class TcpSock;
class PidFd;
class NlSock;
class PacketSock;
class PmemBuf;
class SignalFd;
class Inotify;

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
  [[nodiscard]] static KResult<KRefPtr<File>> open_service_image(
      KRefPtr<Vnode> node, size_t alignment = 4096);
  // Unlike ext4d, loopd can depend on an independent ext4 mount.
  [[nodiscard]] static KResult<KRefPtr<File>> open_loop_image(
      KRefPtr<Vnode> node, uint64_t& bytes);
  /* Console Device backed by the global UART (stdin/out/err, /console). */
  [[nodiscard]] static KRefPtr<File> open_console(int flags);
  /* Wrap an already-opened Device (e.g. LoadedDevice from DevRegistry). */
  [[nodiscard]] static KRefPtr<File> adopt_device(std::unique_ptr<Device> dev,
                                                  int flags)
      pre(dev != nullptr);
  [[nodiscard]] static KRefPtr<File> open_pipe(const KRefPtr<Pipe>& pipe,
                                               bool write_end)
      pre(static_cast<bool>(pipe));
  /* Read end whose cursor is pipe fan-out slot |index|. Does not replace
   * the original read end's SIGIO target. */
  [[nodiscard]] static KRefPtr<File> open_pipe_fanout(const KRefPtr<Pipe>& pipe,
                                                      int index)
      pre(static_cast<bool>(pipe))
      pre(index >= 0);
  [[nodiscard]] static KRefPtr<File> open_eventfd(std::unique_ptr<EventFd> efd)
      pre(efd != nullptr);
  [[nodiscard]] static KRefPtr<File> open_timerfd(std::unique_ptr<TimerFd> tfd)
      pre(tfd != nullptr);
  [[nodiscard]] static KRefPtr<File> open_signalfd(std::unique_ptr<SignalFd> sfd,
                                                   int flags)
      pre(sfd != nullptr);
  [[nodiscard]] static KRefPtr<File> open_inotify(std::unique_ptr<Inotify> in,
                                                  int flags)
      pre(in != nullptr);
  [[nodiscard]] static KRefPtr<File> open_epoll(std::unique_ptr<Epoll> ep)
      pre(ep != nullptr);
  [[nodiscard]] static KRefPtr<File> open_unix(std::unique_ptr<UnixSock> sock)
      pre(sock != nullptr);
  [[nodiscard]] static KRefPtr<File> open_udp(std::unique_ptr<UdpSock> sock)
      pre(sock != nullptr);
  [[nodiscard]] static KRefPtr<File> open_tcp(std::unique_ptr<TcpSock> sock)
      pre(sock != nullptr);
  [[nodiscard]] static KRefPtr<File> open_inet(
      std::unique_ptr<InetSocketBackend> sock) pre(sock != nullptr);
  [[nodiscard]] static KRefPtr<File> open_nl(std::unique_ptr<NlSock> sock)
      pre(sock != nullptr);
  [[nodiscard]] static KRefPtr<File> open_packet(std::unique_ptr<PacketSock> sock)
      pre(sock != nullptr);
  [[nodiscard]] static KRefPtr<File> open_pidfd(std::unique_ptr<PidFd> pfd)
      pre(pfd != nullptr);
  [[nodiscard]] static KRefPtr<File> open_pmem(std::unique_ptr<PmemBuf> buf,
                                              int access = VFS_O_RDWR)
      pre(buf != nullptr);

  void ref();
  void put();
  // Keep the device alive for unsubscribe without keeping epoll watches open.
  void ref_poll_pin() {
    ref();
    ++poll_pins_;
  }
  void put_poll_pin();

  [[nodiscard]] Device* device() const;
  [[nodiscard]] TimerFd* timerfd() const;
  [[nodiscard]] SignalFd* signalfd() const;
  [[nodiscard]] Inotify* inotify() const;
  [[nodiscard]] Epoll* epoll() const;
  [[nodiscard]] Pipe* pipe() const;
  [[nodiscard]] bool pipe_write_end() const;
  /* Fan-out cursor, or -1 for the original read end. */
  [[nodiscard]] int pipe_fanout() const;
  [[nodiscard]] Vnode* vnode() const;
  // O_PATH can anchor a lookup or a rule, but not reads, writes or mmap.
  [[nodiscard]] Vnode* path_node() const {
    return device() ? device()->as_path() : vnode();
  }
  [[nodiscard]] UnixSock* unix_sock() const;
  [[nodiscard]] UdpSock* udp_sock() const;
  [[nodiscard]] TcpSock* tcp_sock() const;
  [[nodiscard]] InetSocketBackend* inet_sock() const;
  [[nodiscard]] NlSock* nl_sock() const;
  [[nodiscard]] PacketSock* packet_sock() const;
  [[nodiscard]] PidFd* pidfd() const;
  [[nodiscard]] PmemBuf* pmem() const;

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len);
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len);
  /* Positioned I/O. Does not change the file offset. Pipes and other
   * non-seekable files are rejected; the syscall returns ESPIPE for those. */
  [[nodiscard]] bool seekable() const;
  [[nodiscard]] int64_t position() const {
    return static_cast<int64_t>(offset_);
  }
  [[nodiscard]] int64_t byte_size() const;
  [[nodiscard]] KResult<int64_t> pread(uintptr_t user_buf, size_t len,
                                       size_t pos);
  [[nodiscard]] KResult<int64_t> pwrite(uintptr_t user_buf, size_t len,
                                        size_t pos);
  [[nodiscard]] KResult<int64_t> ioctl(unsigned long req, uintptr_t arg);
  /* SEEK_SET/CUR/END (0/1/2). Pipes and sockets refuse. A device may
   * implement seek; the default still refuses. */
  [[nodiscard]] KResult<int64_t> seek(int64_t offset, int whence);
  /* Next directory entry into a DaveGuestDirEntry; 0 at end-of-dir. */
  [[nodiscard]] KResult<int64_t> readdir(uintptr_t entry_uaddr);
  /* Linux getdents64: pack dirent64 records into |buf_uaddr|. */
  [[nodiscard]] KResult<int64_t> getdents64(uintptr_t buf_uaddr, size_t count);
  /* File status flags (access mode, O_APPEND, O_NONBLOCK, O_SYNC). Shared by
   * all descriptors that refer to this open file (dup), as in POSIX. */
  [[nodiscard]] int status_flags() const {
    return flags_ & (VFS_O_PATH | VFS_O_ACCMODE | VFS_O_APPEND | VFS_O_NONBLOCK |
                     VFS_O_ASYNC | VFS_O_DSYNC | VFS_O_SYNC);
  }
  void set_status_flags(int flags) {
    constexpr int kMutable = VFS_O_APPEND | VFS_O_NONBLOCK | VFS_O_ASYNC |
                             VFS_O_DSYNC | VFS_O_SYNC;
    flags_ = (flags_ & ~kMutable) | (flags & kMutable);
  }
  /* Write shared pages and flush the filesystem. Used by O_SYNC / aio_fsync. */
  [[nodiscard]] KStatus sync_now();
  /* F_GETOWN / F_SETOWN. A positive value is a pid; a negative value is a
   * process-group id. 0 means no owner. With O_ASYNC, readiness posts
   * owner_sig_ (SIGIO by default, or F_SETSIG). */
  [[nodiscard]] int owner() const { return owner_; }
  void set_owner(int pid) { owner_ = pid; }
  [[nodiscard]] int owner_sig() const { return owner_sig_; }
  void set_owner_sig(int sig) { owner_sig_ = sig; }
  void maybe_sigio();
  [[nodiscard]] KStatus fill_status(struct DaveWireStatus* out) const
      pre(out != nullptr);
  [[nodiscard]] uint16_t poll(uint16_t events) const;

  void poll_subscribe(PollWaiter& w);
  void poll_unsubscribe(PollWaiter& w);

  struct SockOpts {
    bool reuseaddr = false;
    bool reuseport = false;
    bool broadcast = false;
    bool non_tcp_keepalive = false;  /* TCP stores its options on TcpSock. */
    bool tcp_nodelay = false;
    bool passcred = false;
    uint32_t sndbuf = 65536;
    uint32_t rcvbuf = 65536;
    int64_t rcvtimeo_us = 0;
    int64_t sndtimeo_us = 0;
    int last_error = 0;
  };
  SockOpts& sock_opts() { return sock_opts_; }
  const SockOpts& sock_opts() const { return sock_opts_; }

 private:
  File() = default;
  ~File();
  friend class KRefPtr<File>;
  friend class Epoll;

  [[nodiscard]] KResult<int64_t> next_dirent(struct DaveGuestDirEntry* out);
  [[nodiscard]] KResult<int64_t> read_at_pos(uintptr_t user_buf, size_t len,
                                            size_t pos, bool advance);
  [[nodiscard]] KResult<int64_t> write_at_pos(uintptr_t user_buf, size_t len,
                                             size_t pos, bool advance);

  OpenObject open_;
  size_t offset_ = 0;
  uint32_t image_bytes_ = 0;  // fixed length of a filesystem-backed loop grant
  int flags_ = 0;
  int owner_ = 0;
  int owner_sig_ = 0; /* 0 ⇒ SIGIO when O_ASYNC */
  int ref_ = 0;
  int poll_pins_ = 0;
  EpollWatch* watches_ = nullptr;
  SockOpts sock_opts_{};
};

static_assert(IntrusiveRefCounted<File>);
static_assert(KernelObject<File>);
