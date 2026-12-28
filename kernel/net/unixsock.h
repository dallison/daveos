#pragma once

#include "device.h"
#include "kresult.h"
#include "mutex.h"
#include "pipe.h"
#include "poll.h"
#include "poll_wait.h"
#include "vfs.h"

#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

class File;

inline constexpr int DAVEOS_AF_UNIX = 1;
inline constexpr int DAVEOS_SOCK_STREAM = 1;
inline constexpr int DAVEOS_SOCK_DGRAM = 2;
inline constexpr int DAVEOS_SOCK_SEQPACKET = 5;
inline constexpr size_t DAVEOS_UNIX_PATH_MAX = 108;
inline constexpr size_t DAVEOS_UNIX_BACKLOG_MAX = 4096;
/* Linux net.core.wmem_default; one datagram may be this large. */
inline constexpr size_t DAVEOS_UNIX_DGRAM_MAX = 212992;
/* Queued datagram bytes per socket (pipe capacity for AF_UNIX dgram). */
inline constexpr size_t DAVEOS_UNIX_DGRAM_BUDGET = 256u * 1024u;
inline constexpr int DAVEOS_SO_REUSEADDR = 2;
inline constexpr int DAVEOS_SO_TYPE = 3;
inline constexpr int DAVEOS_SO_ERROR = 4;
inline constexpr int DAVEOS_SO_BROADCAST = 6;
inline constexpr int DAVEOS_SO_SNDBUF = 7;
inline constexpr int DAVEOS_SO_RCVBUF = 8;
inline constexpr int DAVEOS_SO_KEEPALIVE = 9;
inline constexpr int DAVEOS_SO_REUSEPORT = 15;
inline constexpr int DAVEOS_SO_PASSCRED = 16;
inline constexpr int DAVEOS_SO_RCVTIMEO = 20;
inline constexpr int DAVEOS_SO_SNDTIMEO = 21;
inline constexpr int DAVEOS_SO_BINDTODEVICE = 25;
inline constexpr int DAVEOS_SO_PEERCRED = 17;
inline constexpr int DAVEOS_SO_NOSIGPIPE = 0x1022;
inline constexpr int DAVEOS_SOL_SOCKET = 1;
inline constexpr int DAVEOS_IPPROTO_TCP = 6;
inline constexpr int DAVEOS_TCP_NODELAY = 1;
inline constexpr int DAVEOS_SCM_RIGHTS = 1;
inline constexpr int DAVEOS_SCM_CREDENTIALS = 2;
inline constexpr int DAVEOS_SHUT_RD = 0;
inline constexpr int DAVEOS_SHUT_WR = 1;
inline constexpr int DAVEOS_SHUT_RDWR = 2;

struct DaveosUcred {
  uint32_t pid;
  uint32_t uid;
  uint32_t gid;
};

/* Parsed AF_UNIX address: pathname or abstract (leading NUL stripped). */
struct UnixAddr {
  bool abstract = false;
  char bytes[DAVEOS_UNIX_PATH_MAX]{};
  size_t len = 0;

  [[nodiscard]] std::string_view view() const { return {bytes, len}; }
  [[nodiscard]] bool empty() const { return len == 0 && !abstract; }
};

class UnixSock;

class UnixListen {
 public:
  [[nodiscard]] static KRefPtr<UnixListen> create(bool seqpacket = false);

  void ref();
  void put();

  void attach_vnode(KRefPtr<Vnode> vn);
  [[nodiscard]] Vnode* vnode() const { return vnode_.get(); }

  void attach_abstract(UnixAddr addr);
  void clear_abstract();

  [[nodiscard]] KStatus start(int backlog);
  /* On success returns an owned UnixSock; may return IoBlock. */
  [[nodiscard]] KResult<std::unique_ptr<UnixSock>> accept();
  [[nodiscard]] KStatus connect(UnixSock* client) pre(client != nullptr);

  void shutdown();
  [[nodiscard]] uint16_t poll(uint16_t events) const;
  void poll_subscribe(PollWaiter& w);
  void poll_unsubscribe(PollWaiter& w);

 private:
  explicit UnixListen(bool seqpacket = false) : seqpacket_(seqpacket) {}
  ~UnixListen();
  friend class KRefPtr<UnixListen>;

  static bool cancel_wait_io(Thread* t, void* ctx, int64_t* partial_out);

  struct Pending {
    UnixSock* client = nullptr; /* non-owning; File holds unique_ptr */
    KRefPtr<Pipe> a2b;
    KRefPtr<Pipe> b2a;
    Thread* connector = nullptr;
    uint32_t client_pid = 0;
  };

  [[nodiscard]] std::unique_ptr<UnixSock> take_pending(Pending* p,
                                                       uint32_t server_pid,
                                                       bool wake_connector);
  void abort_pending(Pending* p);

  mutable Mutex lock_;
  KRefPtr<Vnode> vnode_;
  UnixAddr abs_{};
  bool has_abs_ = false;
  int backlog_ = 0;
  bool seqpacket_ = false;
  bool listening_ = false;
  bool closed_ = false;
  std::vector<Pending*> pending_;
  Thread* accept_wait_ = nullptr;
  Process* accept_proc_ = nullptr;
  PollWaitQueue pollers_;
  int ref_ = 0;
};

static_assert(IntrusiveRefCounted<UnixListen>);
static_assert(KernelObject<UnixListen>);

/* Open-file state for an AF_UNIX SOCK_STREAM, SOCK_DGRAM, or SOCK_SEQPACKET
 * socket. */
class UnixSock : public Device {
 public:
  enum class Kind : uint8_t { Stream, Dgram, Seqpacket };
  enum class State : uint8_t { Unbound, Bound, Listening, Connected };

  [[nodiscard]] static std::unique_ptr<UnixSock> create(Kind kind);
  /* Two already-connected stream sockets (no path). */
  [[nodiscard]] static KStatus make_stream_pair(std::unique_ptr<UnixSock>* a,
                                                std::unique_ptr<UnixSock>* b)
      pre(a != nullptr)
      pre(b != nullptr);
  /* Two connected datagram sockets. */
  [[nodiscard]] static KStatus make_dgram_pair(std::unique_ptr<UnixSock>* a,
                                               std::unique_ptr<UnixSock>* b)
      pre(a != nullptr)
      pre(b != nullptr);
  /* Two connected seqpacket sockets. */
  [[nodiscard]] static KStatus make_seqpacket_pair(std::unique_ptr<UnixSock>* a,
                                                   std::unique_ptr<UnixSock>* b)
      pre(a != nullptr)
      pre(b != nullptr);

  ~UnixSock() override;

  [[nodiscard]] Kind kind() const { return kind_; }
  [[nodiscard]] bool is_packet() const {
    return kind_ == Kind::Dgram || kind_ == Kind::Seqpacket;
  }
  [[nodiscard]] bool is_conn() const {
    return kind_ == Kind::Stream || kind_ == Kind::Seqpacket;
  }
  [[nodiscard]] State state() const { return state_; }
  [[nodiscard]] UnixListen* listen() const { return listen_.get(); }
  [[nodiscard]] uint32_t peer_pid() const { return peer_pid_; }
  [[nodiscard]] const UnixAddr& local_addr() const { return local_; }
  [[nodiscard]] bool has_peer_addr() const { return has_peer_addr_; }
  [[nodiscard]] const UnixAddr& peer_addr() const { return peer_addr_; }

  [[nodiscard]] KStatus bind(const UnixAddr& addr);
  [[nodiscard]] KStatus listen(int backlog);
  [[nodiscard]] KResult<std::unique_ptr<UnixSock>> accept();
  [[nodiscard]] KStatus connect(const UnixAddr& addr);

  /* Called when the pathname Sock vnode is unlinked. */
  void unbind_path();

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> sendto(uintptr_t user_buf, size_t len,
                                        const UnixAddr* dest);
  /* Kernel-buffer send (already-copied bytes); consumes pending SCM. */
  [[nodiscard]] KResult<int64_t> sendto_kbuf(const uint8_t* data, size_t len,
                                             const UnixAddr* dest);
  [[nodiscard]] KResult<int64_t> recvfrom(uintptr_t user_buf, size_t len,
                                          UnixAddr* src_out);

  [[nodiscard]] KStatus send_rights(int fd);
  [[nodiscard]] KResult<File*> recv_file();
  [[nodiscard]] Pipe* inbound() const { return in_.get(); }
  [[nodiscard]] Pipe* outbound() const { return out_.get(); }
  [[nodiscard]] KStatus shutdown(int how);

  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter& w) override;
  void poll_unsubscribe(PollWaiter& w) override;

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] UnixSock* as_unix() override { return this; }

  /* Abstract-name registry (pathname binds use the VFS). */
  [[nodiscard]] static KStatus abs_bind_listen(const UnixAddr& addr,
                                               UnixListen* ln);
  [[nodiscard]] static KStatus abs_bind_dgram(const UnixAddr& addr,
                                              UnixSock* sock);
  static void abs_unbind_listen(UnixListen* listen);
  static void abs_unbind_dgram(UnixSock* sock);
  [[nodiscard]] static UnixListen* abs_find_listen(const UnixAddr& addr);
  [[nodiscard]] static UnixSock* abs_find_dgram(const UnixAddr& addr);

 private:
  explicit UnixSock(Kind kind) : kind_(kind) {}
  friend class UnixListen;

  static bool cancel_dgram_io(Thread* t, void* ctx, int64_t* partial_out);

  void become_connected(const KRefPtr<Pipe>& out, const KRefPtr<Pipe>& in,
                        uint32_t peer_pid);
  void close_endpoints();
  [[nodiscard]] KStatus bind_pathname(const UnixAddr& addr);
  [[nodiscard]] KStatus bind_abstract(const UnixAddr& addr);
  [[nodiscard]] UnixSock* resolve_dgram(const UnixAddr& addr) const;
  [[nodiscard]] KResult<int64_t> dgram_enqueue(const uint8_t* data, size_t len,
                                               const UnixAddr& from,
                                               File* scm);
  void dgram_wake();
  void notify_peer_closed();

  Kind kind_ = Kind::Stream;
  State state_ = State::Unbound;
  KRefPtr<UnixListen> listen_;
  KRefPtr<Pipe> out_;
  KRefPtr<Pipe> in_;
  KRefPtr<Vnode> bind_vn_;
  UnixAddr local_{};
  UnixAddr peer_addr_{};
  UnixSock* peer_dgram_ = nullptr; /* non-owning connected peer */
  uint32_t peer_pid_ = 0;
  bool shut_rd_ = false;
  bool shut_wr_ = false;
  bool peer_closed_ = false;
  /* Which ends this socket attached, so close and shutdown detach once. */
  bool out_writer_ = false;
  bool in_reader_ = false;
  bool in_writer_ = false;
  /* Unconnected dgram: fd number waiting for the next send. */
  int pending_sender_ = 0;
  int pending_fd_ = -1;
  bool has_peer_addr_ = false;

  struct DgramMsg {
    std::unique_ptr<uint8_t[]> data;
    size_t len = 0;
    File* scm = nullptr;
    UnixAddr from{};
  };

  mutable Mutex dgram_lock_;
  std::vector<DgramMsg> inbox_;
  size_t inbox_bytes_ = 0;
  Thread* dgram_wait_ = nullptr;
  Process* dgram_proc_ = nullptr;
  PollWaitQueue dgram_pollers_;
  File* pending_scm_ = nullptr;
};
