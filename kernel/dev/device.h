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
class InetSocketBackend;
class PidFd;
class NlSock;
class PacketSock;
class MqDevice;
class PmemBuf;
class SignalFd;
class Inotify;
class Namespace;
class Vnode;
namespace Landlock { class Ruleset; }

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
  [[nodiscard]] virtual KResult<int64_t> ioctl(unsigned long req, uintptr_t arg);
  /* SEEK_SET / SEEK_CUR / SEEK_END. The default refuses, which is what
   * pipes, sockets, and the console want. A framebuffer overrides it. */
  [[nodiscard]] virtual KResult<int64_t> seek(int64_t offset, int whence);
  [[nodiscard]] virtual uint16_t poll(uint16_t events) const;
  virtual void poll_subscribe(PollWaiter& w);
  virtual void poll_unsubscribe(PollWaiter& w);

  /* File type bits for fstat (VFS_S_IF* | perms). */
  [[nodiscard]] virtual uint32_t mode() const = 0;
  /* True when lseek/pread/pwrite are meaningful (block devices, fb). */
  [[nodiscard]] virtual bool seekable() const { return false; }
  [[nodiscard]] virtual KStatus fill_status(DaveWireStatus* out) const;

  [[nodiscard]] virtual Pipe* as_pipe() { return nullptr; }
  [[nodiscard]] virtual bool pipe_write_end() const { return false; }
  /* Fan-out cursor, or -1 for the original pipe read end. */
  [[nodiscard]] virtual int pipe_fanout() const { return -1; }
  [[nodiscard]] virtual EventFd* as_eventfd() { return nullptr; }
  [[nodiscard]] virtual TimerFd* as_timerfd() { return nullptr; }
  [[nodiscard]] virtual Epoll* as_epoll() { return nullptr; }
  [[nodiscard]] virtual UnixSock* as_unix() { return nullptr; }
  [[nodiscard]] virtual UdpSock* as_udp() { return nullptr; }
  [[nodiscard]] virtual TcpSock* as_tcp() { return nullptr; }
  [[nodiscard]] virtual InetSocketBackend* as_inet() { return nullptr; }
  [[nodiscard]] virtual PidFd* as_pidfd() { return nullptr; }
  [[nodiscard]] virtual NlSock* as_nl() { return nullptr; }
  [[nodiscard]] virtual PacketSock* as_packet() { return nullptr; }
  [[nodiscard]] virtual MqDevice* as_mqueue() { return nullptr; }
  [[nodiscard]] virtual PmemBuf* as_pmem() { return nullptr; }
  [[nodiscard]] virtual SignalFd* as_signalfd() { return nullptr; }
  [[nodiscard]] virtual Inotify* as_inotify() { return nullptr; }
  [[nodiscard]] virtual Namespace* as_ns() { return nullptr; }
  [[nodiscard]] virtual Landlock::Ruleset* as_ruleset() { return nullptr; }
  [[nodiscard]] virtual Vnode* as_path() { return nullptr; }
};

