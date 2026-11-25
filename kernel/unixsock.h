#pragma once

#include "device.h"
#include "kresult.h"
#include "mutex.h"
#include "poll.h"
#include "poll_wait.h"
#include "vfs.h"

#include <cstdint>
#include <inplace_vector>
#include <memory>
#include <string_view>

inline constexpr int DAVEOS_AF_UNIX = 1;
inline constexpr int DAVEOS_SOCK_STREAM = 1;
inline constexpr size_t DAVEOS_UNIX_PATH_MAX = 108;
inline constexpr size_t DAVEOS_UNIX_BACKLOG_MAX = 8;
inline constexpr int DAVEOS_SO_PEERCRED = 17;
inline constexpr int DAVEOS_SOL_SOCKET = 1;
inline constexpr int DAVEOS_SCM_RIGHTS = 1;
inline constexpr int DAVEOS_SHUT_RD = 0;
inline constexpr int DAVEOS_SHUT_WR = 1;
inline constexpr int DAVEOS_SHUT_RDWR = 2;

struct DaveosUcred {
  uint32_t pid;
  uint32_t uid;
  uint32_t gid;
};

class UnixSock;

class UnixListen {
 public:
  [[nodiscard]] static KRefPtr<UnixListen> create();

  void ref();
  void put();

  void attach_vnode(KRefPtr<Vnode> vn);
  [[nodiscard]] Vnode* vnode() const { return vnode_.get(); }

  [[nodiscard]] KStatus start(int backlog);
  /* On success returns an owned UnixSock; may return IoBlock. */
  [[nodiscard]] KResult<std::unique_ptr<UnixSock>> accept();
  [[nodiscard]] KStatus connect(UnixSock* client) pre(client != nullptr);

  void shutdown();
  [[nodiscard]] uint16_t poll(uint16_t events) const;
  void poll_subscribe(PollWaiter* w);
  void poll_unsubscribe(PollWaiter* w);

 private:
  UnixListen() = default;
  ~UnixListen();
  friend class KRefPtr<UnixListen>;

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
  int backlog_ = 0;
  bool listening_ = false;
  bool closed_ = false;
  std::inplace_vector<Pending*, DAVEOS_UNIX_BACKLOG_MAX> pending_;
  Thread* accept_wait_ = nullptr;
  Process* accept_proc_ = nullptr;
  PollWaitQueue pollers_;
  int ref_ = 0;
};

static_assert(IntrusiveRefCounted<UnixListen>);
static_assert(KernelObject<UnixListen>);

/* Open-file state for an AF_UNIX SOCK_STREAM socket. */
class UnixSock : public Device {
 public:
  enum class State : uint8_t { Unbound, Bound, Listening, Connected };

  [[nodiscard]] static std::unique_ptr<UnixSock> create();
  ~UnixSock() override;

  [[nodiscard]] State state() const { return state_; }
  [[nodiscard]] UnixListen* listen() const { return listen_.get(); }
  [[nodiscard]] uint32_t peer_pid() const { return peer_pid_; }

  [[nodiscard]] KStatus bind(std::string_view path);
  [[nodiscard]] KStatus listen(int backlog);
  [[nodiscard]] KResult<std::unique_ptr<UnixSock>> accept();
  [[nodiscard]] KStatus connect(std::string_view path);

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KStatus send_file(File* file) pre(file != nullptr);
  [[nodiscard]] KResult<File*> recv_file();
  [[nodiscard]] KStatus shutdown(int how);

  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter* w) override;
  void poll_unsubscribe(PollWaiter* w) override;

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] UnixSock* as_unix() override { return this; }

 private:
  UnixSock() = default;
  friend class UnixListen;

  void become_connected(KRefPtr<Pipe> out, KRefPtr<Pipe> in, uint32_t peer_pid);
  void close_endpoints();

  State state_ = State::Unbound;
  KRefPtr<UnixListen> listen_;
  KRefPtr<Pipe> out_;
  KRefPtr<Pipe> in_;
  uint32_t peer_pid_ = 0;
  bool shut_rd_ = false;
  bool shut_wr_ = false;
};

