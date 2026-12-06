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

/* Default pipe ring, and the largest size F_SETPIPE_SZ will set. */
inline constexpr size_t PIPE_CAP_DEFAULT = 65536;
inline constexpr size_t PIPE_CAP_MAX = 1024u * 1024u;
/* Legacy alias used by docs / call sites that mean "default capacity". */
#define PIPE_CAP PIPE_CAP_DEFAULT

/* Side-channel capacity for SCM_RIGHTS-style fd passing on pipes. */
inline constexpr size_t PIPE_FD_QUEUE = 64;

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
  /* F_GETPIPE_SZ / F_SETPIPE_SZ. Returns the capacity, or -errno. */
  [[nodiscard]] int64_t fcntl_size(int cmd, int64_t arg);
  /* Bytes buffered and readable now (FIONREAD). */
  [[nodiscard]] size_t readable() const { return used_; }

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len);
  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len);
  /*
   * Kernel-buffer write (no UAccess). Non-blocking: returns Again if the
   * ring cannot take |len| bytes, IoBlock is never returned.
   */
  [[nodiscard]] KStatus try_write_kernel(const void* src, size_t len)
      pre(src != nullptr || len == 0);
  [[nodiscard]] uint16_t poll(bool write_end, uint16_t events) const;

  void poll_subscribe(PollWaiter& w);
  void poll_unsubscribe(PollWaiter& w);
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

  mutable Mutex lock_;
  std::unique_ptr<uint8_t[]> buf_;
  size_t capacity_ = 0;
  size_t head_ = 0;
  size_t used_ = 0;
  int nreaders_ = 0;
  int nwriters_ = 0;
  int ref_ = 0;
  PollWaitQueue pollers_;
  /* Non-owning: File lifetime owns PipeDevice which holds this Pipe. */
  File* end_files_[2]{}; /* [0]=read end File, [1]=write end File */

  Thread* reader_wait_ = nullptr;
  Process* reader_proc_ = nullptr;
  uintptr_t reader_buf_ = 0;
  size_t reader_len_ = 0;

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
  PipeDevice(KRefPtr<Pipe> pipe, bool write_end) pre(static_cast<bool>(pipe));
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

 private:
  KRefPtr<Pipe> pipe_;
  bool write_end_ = false;
};
