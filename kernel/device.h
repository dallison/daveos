#pragma once

#include "kresult.h"
#include "poll.h"

#include <cstdint>

struct DaveWireStatus;
struct PollWaiter;
class Pipe;
class EventFd;
class TimerFd;
class Epoll;
class UnixSock;
class UdpSock;
class TcpSock;
class PidFd;
class NlSock;
class PtyEnd;

/*
 * Open-file backend for non-vnode descriptors (console, pipes, eventfd,
 * sockets, …). File holds at most one Device; typed access uses as_*()
 * (no RTTI).
 */
class Device {
 public:
  virtual ~Device() = default;

  [[nodiscard]] virtual KResult<int64_t> read(uintptr_t user_buf, size_t len);
  [[nodiscard]] virtual KResult<int64_t> write(uintptr_t user_buf, size_t len);
  [[nodiscard]] virtual uint16_t poll(uint16_t events) const;
  virtual void poll_subscribe(PollWaiter* w);
  virtual void poll_unsubscribe(PollWaiter* w);

  /* File type bits for fstat (VFS_S_IF* | perms). */
  [[nodiscard]] virtual uint32_t mode() const = 0;
  [[nodiscard]] virtual KStatus fill_status(DaveWireStatus* out) const;

  [[nodiscard]] virtual Pipe* as_pipe() { return nullptr; }
  [[nodiscard]] virtual bool pipe_write_end() const { return false; }
  [[nodiscard]] virtual EventFd* as_eventfd() { return nullptr; }
  [[nodiscard]] virtual TimerFd* as_timerfd() { return nullptr; }
  [[nodiscard]] virtual Epoll* as_epoll() { return nullptr; }
  [[nodiscard]] virtual UnixSock* as_unix() { return nullptr; }
  [[nodiscard]] virtual UdpSock* as_udp() { return nullptr; }
  [[nodiscard]] virtual TcpSock* as_tcp() { return nullptr; }
  [[nodiscard]] virtual PidFd* as_pidfd() { return nullptr; }
  [[nodiscard]] virtual NlSock* as_nl() { return nullptr; }
  [[nodiscard]] virtual PtyEnd* as_pty() { return nullptr; }

  /* True for TTY/console devices; gates terminal ioctls (isatty etc.). */
  [[nodiscard]] virtual bool is_terminal() const { return false; }
};

