#include "pipe.h"

#include "daveos_syscalls.h"
#include "file.h"
#include "irqsave.h"
#include "memacct.h"
#include "process.h"
#include "sched.h"
#include "thread.h"
#include "uaccess.h"
#include "vfs.h"

#include <new>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

void FileReleaser::operator()(File* f) const {
  if (f != nullptr) {
    f->put();
  }
}

namespace {

[[nodiscard]] OwnedFile own_file(File* f) {
  if (f != nullptr) {
    f->ref();
  }
  return OwnedFile(f);
}

void wake_one(Thread* t) {
  if (t != nullptr) {
    scheduler.wake(*t);
  }
}

/*
 * Wakers can store x0 on a stale IRQ frame. block_switch copies
 * block_result into the live SVC trap frame.
 */
void publish_block_result(Thread* t, int64_t result) {
  thread_complete_io(*t, result);
}

}  // namespace

namespace {

/* Linux rounds F_SETPIPE_SZ up to a power-of-two number of pages. */
size_t round_pipe_size(uint64_t arg, bool* too_big) {
  constexpr size_t page = 4096;
  *too_big = false;
  if (arg < page) {
    arg = page;
  }
  size_t pages = static_cast<size_t>((arg + page - 1) / page);
  size_t pow2 = 1;
  while (pow2 < pages) {
    if (pow2 > (SIZE_MAX / 2)) {
      *too_big = true;
      return 0;
    }
    pow2 *= 2;
  }
  if (pow2 > PIPE_CAP_MAX / page) {
    *too_big = true;
    return 0;
  }
  return pow2 * page;
}

}  // namespace

int64_t Pipe::fcntl_size(int cmd, int64_t arg) {
  if (channel_) {
    return fcntl_channel(cmd, arg);
  }
  constexpr int kSet = 1031; /* F_SETPIPE_SZ */
  constexpr int kGet = 1032; /* F_GETPIPE_SZ */
  if (cmd == kGet) {
    MutexGuard g(lock_);
    return static_cast<int64_t>(capacity_);
  }
  if (cmd != kSet) {
    return -DAVEOS_EINVAL;
  }
  if (arg <= 0) {
    return -DAVEOS_EINVAL;
  }
  bool too_big = false;
  size_t neu = round_pipe_size(static_cast<uint64_t>(arg), &too_big);
  if (too_big || neu == 0 || neu > PIPE_CAP_MAX) {
    return -DAVEOS_EPERM;
  }
  auto nbuf = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[neu]);
  if (!nbuf) {
    return -DAVEOS_ENOMEM;
  }
  bool grew = false;
  {
    MutexGuard g(lock_);
    if (neu == capacity_) {
      return static_cast<int64_t>(neu);
    }
    if (used_ > neu) {
      return -DAVEOS_EBUSY;
    }
    size_t first = capacity_ - head_;
    if (first > used_) {
      first = used_;
    }
    if (first > 0) {
      memcpy(nbuf.get(), buf_.get() + head_, first);
    }
    if (used_ > first) {
      memcpy(nbuf.get() + first, buf_.get(), used_ - first);
    }
    memacct::heap_sub(memacct::HeapUse::Pipe, capacity_);
    memacct::heap_add(memacct::HeapUse::Pipe, neu);
    buf_ = std::move(nbuf);
    capacity_ = neu;
    head_ = 0;
    grew = neu > 0;
  }
  if (grew) {
    try_complete_writer();
    wake_pollers();
  }
  return static_cast<int64_t>(neu);
}

KRefPtr<Pipe> Pipe::create(size_t capacity) {
  Pipe* pipe = new (std::nothrow) Pipe();
  if (pipe == nullptr) {
    return {};
  }
  pipe->buf_.reset(new (std::nothrow) uint8_t[capacity]);
  if (!pipe->buf_) {
    delete pipe;
    return {};
  }
  memset(pipe->buf_.get(), 0, capacity);
  pipe->capacity_ = capacity;
  memacct::heap_add(memacct::HeapUse::Pipe, capacity);
  pipe->ref_ = 1;
  return KRefPtr<Pipe>::adopt(pipe);
}

void Pipe::ref() { ref_++; }

void Pipe::put() {
  ref_--;
  if (ref_ <= 0) {
    delete this;
  }
}

void Pipe::drain_fd_queue() {
  while (fd_used_ > 0) {
    fd_q_[fd_head_].reset();
    fd_head_ = (fd_head_ + 1) % PIPE_FD_QUEUE;
    fd_used_--;
  }
  fd_pending_send_.reset();
}

/* Defined with the subspace channel so PipeChannel is complete there. */

void Pipe::set_end_file(bool write_end, File* file) {
  MutexGuard g(lock_);
  /* Non-owning observer; File must outlive this registration. */
  end_files_[write_end ? 1 : 0] = file;
}

void Pipe::clear_end_file(bool write_end, File* file) {
  MutexGuard g(lock_);
  if (end_files_[write_end ? 1 : 0] == file) {
    end_files_[write_end ? 1 : 0] = nullptr;
  }
}

void Pipe::wake_pollers(bool sigio) {
  File* notify[2]{};
  {
    MutexGuard g(lock_);
    pollers_.wake_all();
    for (auto* w = socket_out_pollers_; w; w = w->socket_out_next) {
      w->signaled = true;
      if (w->thread) {
        scheduler.wake(*w->thread);
      }
    }
    if (sigio) {
      notify[0] = end_files_[0];
      notify[1] = end_files_[1];
    }
  }
  if (!sigio) {
    return;
  }
  for (File* f : notify) {
    if (f != nullptr) {
      f->maybe_sigio();
    }
  }
}

void Pipe::poll_subscribe(PollWaiter& w, bool socket_out) {
  MutexGuard g(lock_);
  if (socket_out) {
    /* The inbound pipe already owns w.next and initialized w.signaled. */
    w.socket_out_next = socket_out_pollers_;
    socket_out_pollers_ = &w;
  } else {
    pollers_.add(&w);
  }
}

void Pipe::poll_unsubscribe(PollWaiter& w, bool socket_out) {
  MutexGuard g(lock_);
  if (!socket_out) {
    pollers_.remove(&w);
    return;
  }
  for (auto** p = &socket_out_pollers_; *p; p = &(*p)->socket_out_next) {
    if (*p == &w) {
      *p = w.socket_out_next;
      w.socket_out_next = nullptr;
      break;
    }
  }
}

void Pipe::activate_proc(Process* proc) {
  Process::current = proc;
  if (proc != nullptr && proc->as.root != nullptr) {
    proc->as.activate();
  }
}

void Pipe::restore_as(Process* saved) {
  Process::current = saved;
  if (saved != nullptr && saved->as.root != nullptr) {
    saved->as.activate();
  } else {
    AddrSpace::activate_kernel();
  }
}

Thread* Pipe::take_reader_locked(int64_t result) {
  if (reader_wait_ == nullptr) {
    return nullptr;
  }
  Thread* t = reader_wait_;
  reader_wait_ = nullptr;
  reader_proc_ = nullptr;
  reader_buf_ = 0;
  reader_len_ = 0;
  reader_msg_ = false;
  publish_block_result(t, result);
  return t;
}

Thread* Pipe::take_writer_locked(int64_t result) {
  if (writer_wait_ == nullptr) {
    return nullptr;
  }
  Thread* t = writer_wait_;
  writer_wait_ = nullptr;
  writer_proc_ = nullptr;
  writer_buf_ = 0;
  writer_len_ = 0;
  publish_block_result(t, result);
  return t;
}

Thread* Pipe::take_fd_reader_locked(int64_t result) {
  if (fd_reader_wait_ == nullptr) {
    return nullptr;
  }
  Thread* t = fd_reader_wait_;
  fd_reader_wait_ = nullptr;
  fd_reader_proc_ = nullptr;
  publish_block_result(t, result);
  return t;
}

Thread* Pipe::take_fd_writer_locked(int64_t result) {
  if (fd_writer_wait_ == nullptr) {
    return nullptr;
  }
  Thread* t = fd_writer_wait_;
  fd_writer_wait_ = nullptr;
  fd_pending_send_.reset();
  publish_block_result(t, result);
  return t;
}

void Pipe::finish_reader(int64_t result) {
  Thread* t = nullptr;
  {
    MutexGuard g(lock_);
    t = take_reader_locked(result);
  }
  wake_one(t);
}

void Pipe::finish_writer(int64_t result) {
  Thread* t = nullptr;
  {
    MutexGuard g(lock_);
    t = take_writer_locked(result);
  }
  wake_one(t);
}

bool Pipe::cancel_wait_io(Thread* t, void* ctx, int64_t* partial_out) {
  (void)partial_out;
  auto* self = static_cast<Pipe*>(ctx);
  OwnedFile drop_file;
  bool cancelled = false;
  {
    MutexGuard g(self->lock_);
    uintptr_t tag = 0;
    {
      IrqSave irq;
      tag = t->io_cancel_tag;
    }
    switch (tag) {
      case kPipeTagReader:
        if (self->reader_wait_ == t) {
          self->reader_wait_ = nullptr;
          self->reader_proc_ = nullptr;
          self->reader_buf_ = 0;
          self->reader_len_ = 0;
          self->reader_msg_ = false;
          cancelled = true;
        }
        break;
      case kPipeTagWriter:
        if (self->writer_wait_ == t) {
          self->writer_wait_ = nullptr;
          self->writer_proc_ = nullptr;
          self->writer_buf_ = 0;
          self->writer_len_ = 0;
          cancelled = true;
        }
        break;
      case kPipeTagFdWriter:
        if (self->fd_writer_wait_ == t) {
          self->fd_writer_wait_ = nullptr;
          drop_file = std::move(self->fd_pending_send_);
          cancelled = true;
        }
        break;
      case kPipeTagFdReader:
        if (self->fd_reader_wait_ == t) {
          self->fd_reader_wait_ = nullptr;
          self->fd_reader_proc_ = nullptr;
          cancelled = true;
        }
        break;
      case kPipeTagFanout:
        cancelled = self->drop_fanout_waiter(t);
        break;
      default:
        break;
    }
  }
  drop_file.reset();
  return cancelled;
}

KResult<int64_t> Pipe::copy_out(uintptr_t user_buf, size_t len) {
  size_t n = len < used_ ? len : used_;
  if (n == 0) {
    return int64_t{0};
  }
  size_t first = capacity_ - head_;
  if (first > n) {
    first = n;
  }
  if (!UAccess::copyout(user_buf, buf_.get() + head_, first)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  if (first < n) {
    if (!UAccess::copyout(user_buf + first, buf_.get(), n - first)) {
      return kerr_t<int64_t>(KError::Fault);
    }
  }
  head_ = (head_ + n) % capacity_;
  used_ -= n;
  return static_cast<int64_t>(n);
}

KResult<int64_t> Pipe::copy_in(uintptr_t user_buf, size_t len) {
  size_t space = capacity_ - used_;
  size_t n = len < space ? len : space;
  if (n == 0) {
    return int64_t{0};
  }
  size_t tail = (head_ + used_) % capacity_;
  size_t first = capacity_ - tail;
  if (first > n) {
    first = n;
  }
  if (!UAccess::copyin(buf_.get() + tail, user_buf, first)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  if (first < n) {
    if (!UAccess::copyin(buf_.get(), user_buf + first, n - first)) {
      return kerr_t<int64_t>(KError::Fault);
    }
  }
  used_ += n;
  return static_cast<int64_t>(n);
}

Thread* Pipe::try_complete_reader_locked() {
  if (channel_) {
    return complete_reader_channel_locked();
  }
  if (reader_wait_ == nullptr) {
    return nullptr;
  }
  if (used_ == 0 && nwriters_ != 0) {
    return nullptr; /* still empty; keep waiting */
  }
  if (used_ == 0) {
    /* EOF: no user copy, so no address-space switch. */
    return take_reader_locked(0);
  }
  /*
   * Hold IRQs across the temporary TTBR0 switch + copy_out. Otherwise a
   * timer tick can sched_from_irq → apply_aspace mid-copy and leave the
   * wrong user map active (or Process::current nullptr), which wedges
   * console RX after the pipeline and can SYNC-halt on the next EL0 fetch.
   */
  IrqSave irq;
  Process* saved = Process::current;
  activate_proc(reader_proc_);
  auto got = copy_out(reader_buf_, reader_len_);
  restore_as(saved);
  int64_t n = got ? *got : -DAVEOS_EFAULT;
  return take_reader_locked(n);
}

Thread* Pipe::try_complete_writer_locked(bool* kick_reader) {
  if (channel_) {
    return complete_writer_channel_locked(kick_reader);
  }
  if (kick_reader != nullptr) {
    *kick_reader = false;
  }
  if (writer_wait_ == nullptr) {
    return nullptr;
  }
  if (nreaders_ == 0) {
    return take_writer_locked(-DAVEOS_EPIPE);
  }
  IrqSave irq;
  Process* saved = Process::current;
  activate_proc(writer_proc_);
  auto got = copy_in(writer_buf_, writer_len_);
  restore_as(saved);
  if (!got) {
    return take_writer_locked(-DAVEOS_EFAULT);
  }
  if (*got == 0) {
    return nullptr; /* still full; keep waiting */
  }
  Thread* tw = take_writer_locked(*got);
  if (kick_reader != nullptr) {
    *kick_reader = true;
  }
  return tw;
}

void Pipe::try_complete_reader() {
  for (;;) {
    Thread* t = nullptr;
    {
      MutexGuard g(lock_);
      t = try_complete_reader_locked();
      if (t == nullptr && channel_) {
        t = complete_fanout_waiter_locked();
      }
    }
    if (t == nullptr) {
      return;
    }
    wake_one(t);
  }
}

void Pipe::try_complete_writer() {
  Thread* tw = nullptr;
  bool kick_reader = false;
  {
    MutexGuard g(lock_);
    tw = try_complete_writer_locked(&kick_reader);
  }
  wake_one(tw);
  if (kick_reader) {
    try_complete_reader();
  }
}

void Pipe::attach_reader() {
  MutexGuard g(lock_);
  nreaders_++;
}

void Pipe::attach_writer() {
  MutexGuard g(lock_);
  nwriters_++;
}

void Pipe::detach_reader() {
  bool wake_epipe = false;
  {
    MutexGuard g(lock_);
    if (nreaders_ > 0) {
      nreaders_--;
    }
    wake_epipe = (nreaders_ == 0);
  }
  if (wake_epipe) {
    finish_writer(-DAVEOS_EPIPE);
    finish_fd_writer(-DAVEOS_EPIPE);
    /* A writer parked on a subspace slot is not on writer_wait_. */
    wake_slot_waiters();
  }
  /* Closing an end is not a SIGIO readiness event. */
  wake_pollers(false);
}

void Pipe::detach_writer() {
  bool wake_eof = false;
  {
    MutexGuard g(lock_);
    if (nwriters_ > 0) {
      nwriters_--;
    }
    if (nwriters_ == 0) {
      flush_stream_locked();
      wake_eof = true;
    }
  }
  if (wake_eof) {
    try_complete_reader(); /* EOF for blocked byte readers */
    try_complete_fd_reader(); /* deliver any queued fds first */
    bool fd_empty = false;
    {
      MutexGuard g(lock_);
      fd_empty = (fd_used_ == 0);
    }
    if (fd_empty) {
      finish_fd_reader(-DAVEOS_EIO);
    }
  }
  wake_pollers(false);
}

KResult<int64_t> Pipe::read(uintptr_t user_buf, size_t len) {
  if (len == 0) {
    return int64_t{0};
  }
  if (channel_) {
    return read_channel(user_buf, len);
  }
  bool kick_writer = false;
  KResult<int64_t> result = int64_t{0};
  {
    MutexGuard g(lock_);
    if (used_ > 0) {
      result = copy_out(user_buf, len);
      kick_writer = result.has_value() && *result > 0;
    } else if (nwriters_ == 0) {
      result = int64_t{0};
    } else if (reader_wait_ != nullptr || io_nonblock_now() || scheduler.current == nullptr ||
               Process::current == nullptr) {
      result = kerr_t<int64_t>(KError::Again);
    } else {
      reader_wait_ = scheduler.current;
      reader_proc_ = Process::current;
      reader_buf_ = user_buf;
      reader_len_ = len;
      thread_arm_io_cancel(*scheduler.current, &Pipe::cancel_wait_io, this,
                           kPipeTagReader);
      scheduler.current->state = THREAD_WAITING;
      thread_apply_sock_timeout();
      result = kerr_t<int64_t>(KError::IoBlock);
    }
  }
  if (kick_writer) {
    try_complete_writer();
    wake_pollers();
  }
  return result;
}

KResult<int64_t> Pipe::write(uintptr_t user_buf, size_t len) {
  if (len == 0) {
    return int64_t{0};
  }
  if (channel_) {
    return write_channel(user_buf, len);
  }
  bool kick_reader = false;
  KResult<int64_t> result = int64_t{0};
  {
    MutexGuard g(lock_);
    if (nreaders_ == 0) {
      /* No KError for EPIPE; the negative errno is the syscall result. */
      result = int64_t{-DAVEOS_EPIPE};
    } else {
      result = copy_in(user_buf, len);
      if (!result) {
        /* fault */
      } else if (*result > 0) {
        kick_reader = true;
      } else if (writer_wait_ != nullptr || io_nonblock_now() || scheduler.current == nullptr ||
                 Process::current == nullptr) {
        result = kerr_t<int64_t>(KError::Again);
      } else {
        writer_wait_ = scheduler.current;
        writer_proc_ = Process::current;
        writer_buf_ = user_buf;
        writer_len_ = len;
        thread_arm_io_cancel(*scheduler.current, &Pipe::cancel_wait_io, this,
                             kPipeTagWriter);
        scheduler.current->state = THREAD_WAITING;
        thread_apply_sock_timeout();
        result = kerr_t<int64_t>(KError::IoBlock);
      }
    }
  }
  if (kick_reader) {
    try_complete_reader();
    wake_pollers();
  }
  return result;
}

KStatus Pipe::try_write_kernel(const void* src, size_t len) {
  if (len == 0) {
    return kok();
  }
  if (channel_) {
    return try_write_channel(src, len);
  }
  if (src == nullptr) {
    return kerr(KError::Inval);
  }
  bool kick_reader = false;
  KStatus st = kok();
  {
    MutexGuard g(lock_);
    if (nreaders_ == 0) {
      st = kerr(KError::Inval);
    } else if (capacity_ - used_ < len) {
      st = kerr(KError::Again);
    } else {
      const auto* bytes = static_cast<const uint8_t*>(src);
      size_t tail = (head_ + used_) % capacity_;
      size_t first = capacity_ - tail;
      if (first > len) {
        first = len;
      }
      memcpy(buf_.get() + tail, bytes, first);
      if (first < len) {
        memcpy(buf_.get(), bytes + first, len - first);
      }
      used_ += len;
      kick_reader = true;
    }
  }
  if (kick_reader) {
    try_complete_reader();
    wake_pollers();
  }
  return st;
}

uint16_t Pipe::poll(bool write_end, uint16_t events) const {
  if (channel_) {
    return poll_channel(write_end, events);
  }
  MutexGuard g(lock_);
  uint16_t rev = 0;
  if (write_end) {
    if ((events & DAVEOS_POLLOUT) != 0 &&
        (used_ < capacity_ || (!socket_owned_ && fd_used_ < PIPE_FD_QUEUE) ||
         nreaders_ == 0)) {
      rev |= DAVEOS_POLLOUT;
    }
    if (nreaders_ == 0) {
      rev |= DAVEOS_POLLERR;
    }
  } else {
    if ((events & DAVEOS_POLLIN) != 0 &&
        (used_ > 0 || fd_used_ > 0 || nwriters_ == 0)) {
      rev |= DAVEOS_POLLIN;
    }
    if (nwriters_ == 0 && used_ == 0 && fd_used_ == 0) {
      rev |= DAVEOS_POLLHUP;
    }
  }
  return rev;
}

void Pipe::finish_fd_reader(int64_t result) {
  Thread* t = nullptr;
  {
    MutexGuard g(lock_);
    t = take_fd_reader_locked(result);
  }
  wake_one(t);
}

void Pipe::finish_fd_writer(int64_t result) {
  Thread* t = nullptr;
  {
    MutexGuard g(lock_);
    t = take_fd_writer_locked(result);
  }
  wake_one(t);
}

void Pipe::try_complete_fd_writer() {
  Thread* t = nullptr;
  bool fail = false;
  bool kick_reader = false;
  {
    MutexGuard g(lock_);
    if (fd_writer_wait_ == nullptr || !fd_pending_send_) {
      return;
    }
    if (nreaders_ == 0) {
      fail = true;
    } else if (fd_used_ >= PIPE_FD_QUEUE) {
      return;
    } else {
      size_t tail = (fd_head_ + fd_used_) % PIPE_FD_QUEUE;
      fd_q_[tail] = std::move(fd_pending_send_);
      fd_used_++;
      t = fd_writer_wait_;
      fd_writer_wait_ = nullptr;
      publish_block_result(t, 0);
      kick_reader = true;
    }
  }
  if (fail) {
    finish_fd_writer(-DAVEOS_EPIPE);
    return;
  }
  wake_one(t);
  if (kick_reader) {
    try_complete_fd_reader();
  }
}

void Pipe::try_complete_fd_reader() {
  Thread* t = nullptr;
  Process* proc = nullptr;
  OwnedFile f;
  {
    MutexGuard g(lock_);
    if (fd_reader_wait_ == nullptr || fd_used_ == 0) {
      return;
    }
    t = fd_reader_wait_;
    proc = fd_reader_proc_;
    fd_reader_wait_ = nullptr;
    fd_reader_proc_ = nullptr;
    f = std::move(fd_q_[fd_head_]);
    fd_head_ = (fd_head_ + 1) % PIPE_FD_QUEUE;
    fd_used_--;
  }
  int64_t result = -1;
  if (f && proc != nullptr) {
    auto installed = proc->fds.adopt_file(f.release());
    if (installed) {
      result = *installed;
    }
  }
  publish_block_result(t, result);
  wake_one(t);
  try_complete_fd_writer();
}

KStatus Pipe::send_file(File& file) {
  bool kick_reader = false;
  {
    MutexGuard g(lock_);
    if (nreaders_ == 0) {
      return kerr(KError::Inval); /* EPIPE */
    }
    if (fd_used_ >= PIPE_FD_QUEUE) {
      if (fd_writer_wait_ != nullptr || fd_pending_send_ ||
          io_nonblock_now() || scheduler.current == nullptr) {
        return kerr(KError::Again);
      }
      fd_pending_send_ = own_file(&file);
      fd_writer_wait_ = scheduler.current;
      thread_arm_io_cancel(*scheduler.current, &Pipe::cancel_wait_io, this,
                           kPipeTagFdWriter);
      scheduler.current->state = THREAD_WAITING;
      return kerr(KError::IoBlock);
    }
    size_t tail = (fd_head_ + fd_used_) % PIPE_FD_QUEUE;
    fd_q_[tail] = own_file(&file);
    fd_used_++;
    kick_reader = true;
  }
  if (kick_reader) {
    try_complete_fd_reader();
    wake_pollers();
  }
  return kok();
}

KResult<File*> Pipe::recv_file() {
  OwnedFile f;
  {
    MutexGuard g(lock_);
    if (fd_used_ == 0) {
      if (nwriters_ == 0) {
        return kerr_t<File*>(KError::NotFound); /* no more fds coming */
      }
      if (fd_reader_wait_ != nullptr || io_nonblock_now() || scheduler.current == nullptr ||
          Process::current == nullptr) {
        return kerr_t<File*>(KError::Again);
      }
      fd_reader_wait_ = scheduler.current;
      fd_reader_proc_ = Process::current;
      thread_arm_io_cancel(*scheduler.current, &Pipe::cancel_wait_io, this,
                           kPipeTagFdReader);
      scheduler.current->state = THREAD_WAITING;
      return kerr_t<File*>(KError::IoBlock);
    }
    f = std::move(fd_q_[fd_head_]);
    fd_head_ = (fd_head_ + 1) % PIPE_FD_QUEUE;
    fd_used_--;
  }
  try_complete_fd_writer();
  wake_pollers();
  return f.release();
}

PipeDevice::PipeDevice(KRefPtr<Pipe> pipe, bool write_end, int fanout)
    : pipe_(std::move(pipe)), write_end_(write_end), fanout_(fanout) {
  if (write_end_) {
    pipe_->attach_writer();
  } else {
    pipe_->attach_reader();
  }
}

PipeDevice::~PipeDevice() {
  if (!pipe_) {
    return;
  }
  if (fanout_ >= 0) {
    pipe_->close_fanout(fanout_);
  }
  if (write_end_) {
    pipe_->detach_writer();
  } else {
    pipe_->detach_reader();
  }
}

KResult<int64_t> PipeDevice::read(uintptr_t user_buf, size_t len) {
  if (write_end_ || !pipe_) {
    return kerr_t<int64_t>(KError::Badf);
  }
  if (fanout_ >= 0) {
    return pipe_->read_fanout(fanout_, user_buf, len);
  }
  return pipe_->read(user_buf, len);
}

KResult<int64_t> PipeDevice::write(uintptr_t user_buf, size_t len) {
  if (!write_end_ || !pipe_) {
    return kerr_t<int64_t>(KError::Badf);
  }
  return pipe_->write(user_buf, len);
}

KResult<int64_t> PipeDevice::ioctl(unsigned long req, uintptr_t arg) {
  if (req == DAVEOS_FIONREAD) {
    if (!pipe_ || arg == 0) {
      return kerr_t<int64_t>(KError::Inval);
    }
    size_t avail = fanout_ >= 0 ? pipe_->fanout_readable(fanout_)
                                : pipe_->readable();
    int32_t n = avail > static_cast<size_t>(INT32_MAX)
                    ? INT32_MAX
                    : static_cast<int32_t>(avail);
    if (!UAccess::copyout(arg, &n, sizeof(n))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    return int64_t{0};
  }
  return kerr_t<int64_t>(KError::Inval);
}

uint16_t PipeDevice::poll(uint16_t events) const {
  if (!pipe_) {
    return DAVEOS_POLLNVAL;
  }
  if (fanout_ >= 0) {
    return pipe_->poll_fanout(fanout_, events);
  }
  return pipe_->poll(write_end_, events);
}

void PipeDevice::poll_subscribe(PollWaiter& w) {
  if (pipe_) {
    pipe_->poll_subscribe(w);
  }
}

void PipeDevice::poll_unsubscribe(PollWaiter& w) {
  if (pipe_) {
    pipe_->poll_unsubscribe(w);
  }
}

uint32_t PipeDevice::mode() const { return VFS_S_IFIFO | 0600; }

Pipe* PipeDevice::as_pipe() { return pipe_.get(); }

bool PipeDevice::pipe_write_end() const { return write_end_; }
