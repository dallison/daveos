#pragma once

#include "device.h"
#include "kref.h"
#include "kresult.h"
#include "mutex.h"
#include "poll_wait.h"

#include <cstddef>
#include <cstdint>
#include <memory>

struct Thread;
class Process;
class File;

/* Puts a File* (+1) without needing a complete File type in this header. */
struct FileReleaser {
  void operator()(File* f) const;
};
using OwnedFile = std::unique_ptr<File, FileReleaser>;

/* Defaults for the subspace channels behind pipes and unix sockets.
 * /proc/sys/kernel/subspace_slots and subspace_slot_size. */
namespace pipe_geom {
inline constexpr int kMinSlots = 1;
inline constexpr int kMaxSlots = 1024;
inline constexpr int64_t kMinSlotSize = 64;
inline constexpr int64_t kMaxSlotSize = 1 << 20;
inline constexpr int kDefaultSlots = 64;
inline constexpr int64_t kDefaultSlotSize = 4096;

[[nodiscard]] int slots();
[[nodiscard]] int64_t slot_size();
[[nodiscard]] KStatus set_slots(int n);
[[nodiscard]] KStatus set_slot_size(int64_t n);
}  // namespace pipe_geom

/* Default pipe ring, and the largest size F_SETPIPE_SZ will set. */
inline constexpr size_t PIPE_CAP_DEFAULT = 65536;
inline constexpr size_t PIPE_CAP_MAX = 1024u * 1024u;
/* Default size for the pipe-buffer syscall when the caller passes 0. */
inline constexpr size_t PIPE_BUF_DEFAULT = 4096;
/* Legacy alias used by docs / call sites that mean "default capacity". */
#define PIPE_CAP PIPE_CAP_DEFAULT

/* Side-channel capacity for SCM_RIGHTS (Linux SCM_MAX_FD). Also the
 * per-sendmsg / per-message fd array ceiling; more is EINVAL. */
inline constexpr size_t PIPE_FD_QUEUE = 253;

struct PipeChannel;

/*
 * Byte stream shared by a pipe's read and write ends.
 * User pipes (pipe/fifo) are a reliable subspace channel: each write is one
 * message, held until every current reader has consumed it. The pipe() read
 * end is one reader. pipe_reader() adds another read fd with its own cursor,
 * so each of those fds receives every later write. dup and fork still share
 * one cursor.
 *
 * A connected unix socket is two of these, one in each direction. Streams
 * and seqpackets are reliable; datagrams are unreliable and one message per
 * read. SCM_RIGHTS dups the files at send and queues a marker message so the
 * stream reader can skip those bytes. The sender may close the fds after
 * sendmsg returns.
 */
class Pipe {
 public:
  [[nodiscard]] static KRefPtr<Pipe> create(
      size_t capacity = PIPE_CAP_DEFAULT)
      pre(capacity > 0)
      pre(capacity <= PIPE_CAP_MAX);
  /* Reliable subspace channel, or the ring if the server cannot take it. */
  [[nodiscard]] static KRefPtr<Pipe> create_user(
      size_t capacity = PIPE_CAP_DEFAULT)
      pre(capacity > 0)
      pre(capacity <= PIPE_CAP_MAX);
  /*
   * One direction of a unix socket. |reliable| is false for SOCK_DGRAM.
   * |packet| delivers one message per read (seqpacket and dgram). A stream
   * falls back to the ring when subspace cannot take the channel; a packet
   * socket does not, because a ring has no message boundaries.
   */
  [[nodiscard]] static KRefPtr<Pipe> create_socket(
      size_t capacity, bool reliable, bool packet)
      pre(capacity > 0)
      pre(capacity <= PIPE_CAP_MAX);

  /*
   * User address of a publisher slot, capacity at least |size| (0 selects
   * PIPE_BUF_DEFAULT). |cap_out| may be null. Again when no slot is free
   * and the caller is non-blocking; otherwise this polls the publisher
   * until one is free.
   */
  [[nodiscard]] KResult<uintptr_t> get_buffer(size_t size, uint64_t* cap_out);

  /*
   * Subspace channel name ("/pipe/N"), including the trailing NUL.
   * False when this pipe is a plain ring, or |cap| is too small.
   */
  [[nodiscard]] bool copy_channel_name(char* dst, size_t cap) const;
  /* False when this pipe is a byte ring. */
  [[nodiscard]] bool copy_geometry(int* num_slots, int64_t* slot_size) const;
  /*
   * Rebuild the subspace channel and recreate its publisher. Unread
   * messages are dropped. Subscribers stay. Again when a read, write,
   * or slot lease is in progress.
   */
  [[nodiscard]] KStatus reshape(int num_slots, int64_t slot_size);

  void ref();
  void put();

  void attach_reader();
  void attach_writer();
  void detach_reader();
  void detach_writer();

  [[nodiscard]] size_t capacity() const { return capacity_; }
  /* F_GETPIPE_SZ / F_SETPIPE_SZ. Returns the capacity, or -errno. */
  [[nodiscard]] int64_t fcntl_size(int cmd, int64_t arg);
  /* Bytes buffered and readable now (FIONREAD). */
  [[nodiscard]] size_t readable() const;

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len);
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len);
  /* Another read fd on this subspace pipe. Notsup for a ring. */
  [[nodiscard]] KResult<int> add_fanout_reader();
  [[nodiscard]] KResult<int64_t> read_fanout(int index, uintptr_t user_buf,
                                            size_t len);
  /*
   * Next whole message on this subspace pipe, with no copy. |index| < 0 is
   * the original read end. The returned pointer stays valid until the next
   * read_msg or read on that cursor, or until the fd is closed. The kernel
   * holds the subspace message across that gap. Notsup for a ring.
   */
  [[nodiscard]] KResult<int64_t> read_msg(int index, uintptr_t user_msg);
  [[nodiscard]] size_t fanout_readable(int index) const;
  [[nodiscard]] uint16_t poll_fanout(int index, uint16_t events) const;
  void close_fanout(int index);
  /*
   * Kernel-buffer write (no UAccess). Non-blocking: returns Again if the
   * ring cannot take |len| bytes, IoBlock is never returned.
   */
  [[nodiscard]] KStatus try_write_kernel(const void* src, size_t len)
      pre(src != nullptr || len == 0);
  /* As try_write_kernel on a subspace pipe, with |tail_len| bytes at
   * |user_tail| in the current process appended to the same message. */
  [[nodiscard]] KStatus try_write_message(const void* head, size_t head_len,
                                          uintptr_t user_tail, size_t tail_len,
                                          bool tail_is_kernel = false)
      pre(head != nullptr);
  /* One subspace message from a kernel buffer. Packet sockets do not
   * short-write. Unreliable sockets return Again instead of blocking. */
  [[nodiscard]] KResult<int64_t> write_kbuf(const void* src, size_t len)
      pre(src != nullptr || len == 0);
  /*
   * Dup |fds| from |sender| into the ancillary queue, then publish a
   * marker message (magic, sender id, count, fd numbers). The sender may
   * close the original descriptors after this returns.
   */
  [[nodiscard]] KStatus publish_rights(int sender, const int* fds, int count)
      pre(fds != nullptr || count == 0);
  /* Non-blocking. Pulls queued rights messages, then one File*. */
  [[nodiscard]] KResult<File*> take_rights();
  /* True when |payload| is a rights marker. Files were already queued at
   * send; |install| is unused and kept for fan-out callers. */
  [[nodiscard]] bool claim_rights_message(const void* payload, size_t len,
                                          bool install);
  [[nodiscard]] bool packet_mode() const { return packet_; }
  [[nodiscard]] bool carries_rights() const { return socket_owned_ && channel_; }
  [[nodiscard]] uint16_t poll(bool write_end, uint16_t events) const;

  void poll_subscribe(PollWaiter& w, bool socket_out = false);
  void poll_unsubscribe(PollWaiter& w, bool socket_out = false);
  void set_end_file(bool write_end, File* file);
  void clear_end_file(bool write_end, File* file);

  /* Pass an open-file description over the pipe (ref taken on success). */
  [[nodiscard]] KStatus send_file(File& file);
  /* Receive a queued file; caller adopts the returned +1 ref. */
  [[nodiscard]] KResult<File*> recv_file();

 private:
  Pipe() = default;
  ~Pipe();
  friend class KRefPtr<Pipe>;

  static bool cancel_wait_io(Thread* t, void* ctx, int64_t* partial_out);

  static constexpr uintptr_t kPipeTagReader = 0;
  static constexpr uintptr_t kPipeTagWriter = 1;
  static constexpr uintptr_t kPipeTagFdWriter = 2;
  static constexpr uintptr_t kPipeTagFdReader = 3;
  static constexpr uintptr_t kPipeTagFanout = 4;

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
  void wake_pollers(bool sigio = true);

  [[nodiscard]] static KRefPtr<Pipe> create_subspace(size_t capacity,
                                                     bool reliable,
                                                     bool socket = false);
  void pull_rights_locked();
  void close_channel();
  [[nodiscard]] KStatus map_channel(Process* proc);
  [[nodiscard]] bool lease_at(Process* proc, uintptr_t user_buf,
                              size_t len) const;
  [[nodiscard]] KStatus wait_pub_slot();
  /* Publisher eventfd: slot retired, or a held lease was published. */
  void wake_slot_waiters();
  [[nodiscard]] KResult<int64_t> read_channel(uintptr_t user_buf, size_t len);
  [[nodiscard]] KResult<int64_t> write_channel(uintptr_t user_buf, size_t len);
  [[nodiscard]] KStatus try_write_channel(const void* src, size_t len,
                                          uintptr_t user_tail = 0,
                                          size_t tail_len = 0,
                                          bool tail_is_kernel = false);
  [[nodiscard]] uint16_t poll_channel(bool write_end, uint16_t events) const;
  [[nodiscard]] int64_t fcntl_channel(int cmd, int64_t arg);
  [[nodiscard]] KResult<size_t> copy_channel_locked(uintptr_t user_buf,
                                                   size_t len, Process* proc,
                                                   bool* saw);
  [[nodiscard]] Thread* complete_reader_channel_locked();
  [[nodiscard]] Thread* complete_writer_channel_locked(bool* kick_reader);
  void arm_writer(uintptr_t user_buf, size_t len);
  void arm_reader(uintptr_t user_buf, size_t len, bool as_msg = false);
  void account_published_locked(size_t n);
  /* Publish the open byte-stream slot. Caller holds lock_. */
  void flush_stream_locked();
  /*
   * Append to the open stream slot. Again: nothing is open or it does not
   * fit. Caller holds lock_.
   */
  [[nodiscard]] KResult<size_t> append_stream_locked(Process* proc,
                                                     uintptr_t user_buf,
                                                     size_t len);
  [[nodiscard]] Thread* complete_fanout_waiter_locked();
  /* Caller holds lock_. True when |t| was waiting on a fan-out read. */
  bool drop_fanout_waiter(Thread* t);

  mutable Mutex lock_;
  std::unique_ptr<PipeChannel> channel_;
  std::unique_ptr<uint8_t[]> buf_;
  size_t capacity_ = 0;
  size_t head_ = 0;
  size_t used_ = 0;
  int nreaders_ = 0;
  int nwriters_ = 0;
  int ref_ = 0;
  /* Seqpacket and dgram: one read returns one message and drops the tail. */
  bool packet_ = false;
  /* Socket channels are private and recognize SCM_RIGHTS markers. */
  bool socket_owned_ = false;
  PollWaitQueue pollers_;
  PollWaiter* socket_out_pollers_ = nullptr;
  /* Non-owning: File lifetime owns PipeDevice which holds this Pipe. */
  File* end_files_[2]{}; /* [0]=read end File, [1]=write end File */

  Thread* reader_wait_ = nullptr;
  Process* reader_proc_ = nullptr;
  uintptr_t reader_buf_ = 0;
  size_t reader_len_ = 0;
  /* reader_buf_ is a pipe_msg struct, not a byte buffer. */
  bool reader_msg_ = false;

  Thread* writer_wait_ = nullptr;
  Process* writer_proc_ = nullptr;
  uintptr_t writer_buf_ = 0;
  size_t writer_len_ = 0;

  /* Ancillary fd queue (independent of the byte ring); each slot owns +1. */
  OwnedFile fd_q_[PIPE_FD_QUEUE]{};
  size_t fd_head_ = 0;
  size_t fd_used_ = 0;
  OwnedFile fd_pending_send_; /* held while sender blocked */

  Thread* fd_reader_wait_ = nullptr;
  Process* fd_reader_proc_ = nullptr;
  Thread* fd_writer_wait_ = nullptr;
};

static_assert(IntrusiveRefCounted<Pipe>);
static_assert(KernelObject<Pipe>);

/* Pipe open-file end as a Device (Pipe itself stays shared/refcounted). */
class PipeDevice : public Device {
 public:
  PipeDevice(KRefPtr<Pipe> pipe, bool write_end, int fanout = -1)
      pre(static_cast<bool>(pipe));
  ~PipeDevice() override;

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override;
  [[nodiscard]] KResult<int64_t> ioctl(unsigned long req,
                                       uintptr_t arg) override;
  [[nodiscard]] uint16_t poll(uint16_t events) const override;
  void poll_subscribe(PollWaiter& w) override;
  void poll_unsubscribe(PollWaiter& w) override;

  [[nodiscard]] uint32_t mode() const override;
  [[nodiscard]] Pipe* as_pipe() override;
  [[nodiscard]] bool pipe_write_end() const override;
  [[nodiscard]] int pipe_fanout() const override { return fanout_; }

 private:
  KRefPtr<Pipe> pipe_;
  bool write_end_ = false;
  /* Index into the pipe's extra readers, or -1 for the original read end. */
  int fanout_ = -1;
};
