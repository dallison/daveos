#include "vfs.h"

#include "irqsave.h"
#include "mutex.h"
#include "process.h"
#include "thread.h"
#include "uaccess.h"
#include "uart.h"
#include "userimg.h"
#include "vmm.h"

#include <new>
#include <stdint.h>
#include <string.h>

namespace {

constexpr uint32_t k_ms_per_tick = 10;

void wake_one(Thread* t) {
  if (t != nullptr) {
    scheduler.wake(t);
  }
}

bool any_waiter_signaled(const PollWaiter* waiters, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (waiters[i].signaled) {
      return true;
    }
  }
  return false;
}

/* Park until a poller is signaled or |deadline| (absolute ticks). */
void poll_park(PollWaiter* waiters, size_t nwaiters, uint32_t deadline,
               bool wait_forever) {
  if (any_waiter_signaled(waiters, nwaiters)) {
    return;
  }
  if (wait_forever) {
    IrqSave lock;
    if (any_waiter_signaled(waiters, nwaiters)) {
      return;
    }
    scheduler.current->state = THREAD_WAITING;
    thread_block();
    return;
  }
  uint32_t now = scheduler.ticks;
  if (now >= deadline) {
    return;
  }
  scheduler.delay(deadline - now);
}

}  // namespace

namespace {

const char k_msg[] = "vfs hello\n";

std::string_view path_basename(std::string_view path) {
  while (!path.empty() && path.front() == '/') {
    path.remove_prefix(1);
  }
  return path;
}

}  // namespace

KRefPtr<Vnode> Vnode::create(VnodeKind kind, std::string_view name,
                             const void* data, size_t size) {
  Vnode* vn = new (std::nothrow) Vnode();
  if (vn == nullptr) {
    return {};
  }
  vn->kind_ = kind;
  vn->ref_ = 1;
  vn->name_.assign(name.data(), name.size());
  if (kind == VnodeKind::Reg) {
    size_t cap = size;
    if (cap == 0) {
      cap = 64;
    }
    if (cap > VFS_REG_MAX) {
      delete vn;
      return {};
    }
    vn->buf_.reset(new (std::nothrow) uint8_t[cap]);
    if (!vn->buf_) {
      delete vn;
      return {};
    }
    if (size > 0 && data != nullptr) {
      memcpy(vn->buf_.get(), data, size);
    } else if (cap > 0) {
      memset(vn->buf_.get(), 0, cap);
    }
    vn->capacity_ = cap;
    vn->size_ = size;
  }
  return KRefPtr<Vnode>::adopt(vn);
}

void Vnode::ref() { ref_++; }

void Vnode::put() {
  ref_--;
  if (ref_ <= 0) {
    delete this;
  }
}

void Vnode::truncate() {
  if (kind_ != VnodeKind::Reg || !buf_) {
    return;
  }
  size_ = 0;
}

KStatus Vnode::ensure_capacity(size_t n) {
  if (kind_ != VnodeKind::Reg) {
    return kerr(KError::Inval);
  }
  if (n <= capacity_) {
    return kok();
  }
  if (n > VFS_REG_MAX) {
    return kerr(KError::Nomem);
  }
  size_t cap = capacity_ == 0 ? 64 : capacity_;
  while (cap < n) {
    if (cap > VFS_REG_MAX / 2) {
      cap = VFS_REG_MAX;
      break;
    }
    cap *= 2;
  }
  if (cap < n) {
    cap = n;
  }
  auto neu = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[cap]);
  if (!neu) {
    return kerr(KError::Nomem);
  }
  if (size_ > 0 && buf_) {
    memcpy(neu.get(), buf_.get(), size_);
  }
  if (cap > size_) {
    memset(neu.get() + size_, 0, cap - size_);
  }
  buf_ = std::move(neu);
  capacity_ = cap;
  return kok();
}

KResult<int64_t> Vnode::write_at(size_t offset, uintptr_t user_buf, size_t len) {
  if (kind_ != VnodeKind::Reg) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0) {
    return int64_t{0};
  }
  if (offset > VFS_REG_MAX || len > VFS_REG_MAX - offset) {
    return kerr_t<int64_t>(KError::Nomem);
  }
  size_t end = offset + len;
  if (auto st = ensure_capacity(end); !st) {
    return kerr_t<int64_t>(st.error());
  }
  if (!UAccess::copyin(buf_.get() + offset, user_buf, len)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  if (end > size_) {
    size_ = end;
  }
  return static_cast<int64_t>(len);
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
    File* f = fd_q_[fd_head_];
    fd_q_[fd_head_] = nullptr;
    fd_head_ = (fd_head_ + 1) % PIPE_FD_QUEUE;
    fd_used_--;
    if (f != nullptr) {
      f->put();
    }
  }
  if (fd_pending_send_ != nullptr) {
    fd_pending_send_->put();
    fd_pending_send_ = nullptr;
  }
}

Pipe::~Pipe() {
  drain_fd_queue();
  if (fd_reader_wait_ != nullptr) {
    finish_fd_reader(-1);
  }
  if (fd_writer_wait_ != nullptr) {
    finish_fd_writer(-1);
  }
  PollWaiter* list = nullptr;
  {
    MutexGuard g(lock_);
    list = pollers_.take_all();
  }
  poll_wake_list(list);
}

void Pipe::wake_pollers() {
  MutexGuard g(lock_);
  pollers_.wake_all();
}

void Pipe::poll_subscribe(PollWaiter* w) {
  MutexGuard g(lock_);
  pollers_.add(w);
}

void Pipe::poll_unsubscribe(PollWaiter* w) {
  MutexGuard g(lock_);
  pollers_.remove(w);
}

void Pipe::activate_proc(Process* proc) {
  Process::current = proc;
  if (proc != nullptr && proc->as.l1 != nullptr) {
    proc->as.activate();
  }
}

void Pipe::restore_as(Process* saved) {
  Process::current = saved;
  if (saved != nullptr && saved->as.l1 != nullptr) {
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
  if (t->sp != nullptr) {
    t->sp->x[0] = static_cast<uint64_t>(result);
  }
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
  if (t->sp != nullptr) {
    t->sp->x[0] = static_cast<uint64_t>(result);
  }
  return t;
}

Thread* Pipe::take_fd_reader_locked(int64_t result) {
  if (fd_reader_wait_ == nullptr) {
    return nullptr;
  }
  Thread* t = fd_reader_wait_;
  fd_reader_wait_ = nullptr;
  fd_reader_proc_ = nullptr;
  if (t->sp != nullptr) {
    t->sp->x[0] = static_cast<uint64_t>(result);
  }
  return t;
}

Thread* Pipe::take_fd_writer_locked(int64_t result) {
  if (fd_writer_wait_ == nullptr) {
    return nullptr;
  }
  Thread* t = fd_writer_wait_;
  fd_writer_wait_ = nullptr;
  if (fd_pending_send_ != nullptr) {
    fd_pending_send_->put();
    fd_pending_send_ = nullptr;
  }
  if (t->sp != nullptr) {
    t->sp->x[0] = static_cast<uint64_t>(result);
  }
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
  if (reader_wait_ == nullptr) {
    return nullptr;
  }
  Process* saved = Process::current;
  activate_proc(reader_proc_);
  int64_t n = 0;
  if (used_ > 0) {
    auto got = copy_out(reader_buf_, reader_len_);
    n = got ? *got : -1;
  } else if (nwriters_ == 0) {
    n = 0; /* EOF */
  } else {
    restore_as(saved);
    return nullptr; /* still empty; keep waiting */
  }
  restore_as(saved);
  return take_reader_locked(n);
}

Thread* Pipe::try_complete_writer_locked(bool* kick_reader) {
  if (kick_reader != nullptr) {
    *kick_reader = false;
  }
  if (writer_wait_ == nullptr) {
    return nullptr;
  }
  if (nreaders_ == 0) {
    return take_writer_locked(-1);
  }
  Process* saved = Process::current;
  activate_proc(writer_proc_);
  auto got = copy_in(writer_buf_, writer_len_);
  restore_as(saved);
  if (!got) {
    return take_writer_locked(-1);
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
  Thread* t = nullptr;
  {
    MutexGuard g(lock_);
    t = try_complete_reader_locked();
  }
  wake_one(t);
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
    finish_writer(-1); /* EPIPE */
    finish_fd_writer(-1);
  }
  wake_pollers();
}

void Pipe::detach_writer() {
  bool wake_eof = false;
  {
    MutexGuard g(lock_);
    if (nwriters_ > 0) {
      nwriters_--;
    }
    wake_eof = (nwriters_ == 0);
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
      finish_fd_reader(-1);
    }
  }
  wake_pollers();
}

KResult<int64_t> Pipe::read(uintptr_t user_buf, size_t len) {
  if (len == 0) {
    return int64_t{0};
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
    } else if (reader_wait_ != nullptr || scheduler.current == nullptr ||
               Process::current == nullptr) {
      result = kerr_t<int64_t>(KError::Again);
    } else {
      reader_wait_ = scheduler.current;
      reader_proc_ = Process::current;
      reader_buf_ = user_buf;
      reader_len_ = len;
      scheduler.current->state = THREAD_WAITING;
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
  bool kick_reader = false;
  KResult<int64_t> result = int64_t{0};
  {
    MutexGuard g(lock_);
    if (nreaders_ == 0) {
      result = kerr_t<int64_t>(KError::Inval);
    } else {
      result = copy_in(user_buf, len);
      if (!result) {
        /* fault */
      } else if (*result > 0) {
        kick_reader = true;
      } else if (writer_wait_ != nullptr || scheduler.current == nullptr ||
                 Process::current == nullptr) {
        result = kerr_t<int64_t>(KError::Again);
      } else {
        writer_wait_ = scheduler.current;
        writer_proc_ = Process::current;
        writer_buf_ = user_buf;
        writer_len_ = len;
        scheduler.current->state = THREAD_WAITING;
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

uint16_t Pipe::poll(bool write_end, uint16_t events) const {
  MutexGuard g(lock_);
  uint16_t rev = 0;
  if (write_end) {
    if ((events & DAVEOS_POLLOUT) != 0 &&
        (used_ < capacity_ || fd_used_ < PIPE_FD_QUEUE || nreaders_ == 0)) {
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
    if (fd_writer_wait_ == nullptr || fd_pending_send_ == nullptr) {
      return;
    }
    if (nreaders_ == 0) {
      fail = true;
    } else if (fd_used_ >= PIPE_FD_QUEUE) {
      return;
    } else {
      size_t tail = (fd_head_ + fd_used_) % PIPE_FD_QUEUE;
      fd_q_[tail] = fd_pending_send_;
      fd_pending_send_ = nullptr;
      fd_used_++;
      t = fd_writer_wait_;
      fd_writer_wait_ = nullptr;
      if (t->sp != nullptr) {
        t->sp->x[0] = 0;
      }
      kick_reader = true;
    }
  }
  if (fail) {
    finish_fd_writer(-1);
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
  File* f = nullptr;
  {
    MutexGuard g(lock_);
    if (fd_reader_wait_ == nullptr || fd_used_ == 0) {
      return;
    }
    t = fd_reader_wait_;
    proc = fd_reader_proc_;
    fd_reader_wait_ = nullptr;
    fd_reader_proc_ = nullptr;
    f = fd_q_[fd_head_];
    fd_q_[fd_head_] = nullptr;
    fd_head_ = (fd_head_ + 1) % PIPE_FD_QUEUE;
    fd_used_--;
  }
  int64_t result = -1;
  if (f != nullptr && proc != nullptr) {
    auto installed = proc->fds.adopt_file(f);
    if (installed) {
      result = *installed;
      f = nullptr; /* adopted */
    }
  }
  if (f != nullptr) {
    f->put();
  }
  if (t->sp != nullptr) {
    t->sp->x[0] = static_cast<uint64_t>(result);
  }
  wake_one(t);
  try_complete_fd_writer();
}

KStatus Pipe::send_file(File* file) {
  bool kick_reader = false;
  {
    MutexGuard g(lock_);
    if (nreaders_ == 0) {
      return kerr(KError::Inval); /* EPIPE */
    }
    if (fd_used_ >= PIPE_FD_QUEUE) {
      if (fd_writer_wait_ != nullptr || fd_pending_send_ != nullptr ||
          scheduler.current == nullptr) {
        return kerr(KError::Again);
      }
      file->ref();
      fd_pending_send_ = file;
      fd_writer_wait_ = scheduler.current;
      scheduler.current->state = THREAD_WAITING;
      return kerr(KError::IoBlock);
    }
    file->ref();
    size_t tail = (fd_head_ + fd_used_) % PIPE_FD_QUEUE;
    fd_q_[tail] = file;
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
  File* f = nullptr;
  {
    MutexGuard g(lock_);
    if (fd_used_ == 0) {
      if (nwriters_ == 0) {
        return kerr_t<File*>(KError::NotFound); /* no more fds coming */
      }
      if (fd_reader_wait_ != nullptr || scheduler.current == nullptr ||
          Process::current == nullptr) {
        return kerr_t<File*>(KError::Again);
      }
      fd_reader_wait_ = scheduler.current;
      fd_reader_proc_ = Process::current;
      scheduler.current->state = THREAD_WAITING;
      return kerr_t<File*>(KError::IoBlock);
    }
    f = fd_q_[fd_head_];
    fd_q_[fd_head_] = nullptr;
    fd_head_ = (fd_head_ + 1) % PIPE_FD_QUEUE;
    fd_used_--;
  }
  try_complete_fd_writer();
  wake_pollers();
  return f;
}

KRefPtr<File> File::open(KRefPtr<Vnode> vnode, int flags) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::move(vnode);
  f->offset_ = 0;
  f->flags_ = flags;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_pipe(const KRefPtr<Pipe>& pipe, bool write_end) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  if (write_end) {
    pipe->attach_writer();
  } else {
    pipe->attach_reader();
  }
  f->open_ = PipeEnd{pipe, write_end};
  f->flags_ = write_end ? VFS_O_WRONLY : VFS_O_RDONLY;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_eventfd(std::unique_ptr<EventFd> efd) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::move(efd);
  f->flags_ = VFS_O_RDWR;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_timerfd(std::unique_ptr<TimerFd> tfd) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::move(tfd);
  f->flags_ = VFS_O_RDONLY;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_epoll(std::unique_ptr<Epoll> ep) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::move(ep);
  f->flags_ = VFS_O_RDWR;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

void File::ref() { ref_++; }

void File::put() {
  ref_--;
  if (ref_ <= 0) {
    delete this;
  }
}

File::~File() {
  /* Detach while the Pipe is still alive; KRefPtr drops afterward. */
  if (auto* end = std::get_if<PipeEnd>(&open_)) {
    if (end->pipe) {
      if (end->write_end) {
        end->pipe->detach_writer();
      } else {
        end->pipe->detach_reader();
      }
    }
  }
}

TimerFd* File::timerfd() const {
  if (auto* p = std::get_if<std::unique_ptr<TimerFd>>(&open_)) {
    return p->get();
  }
  return nullptr;
}

Epoll* File::epoll() const {
  if (auto* p = std::get_if<std::unique_ptr<Epoll>>(&open_)) {
    return p->get();
  }
  return nullptr;
}

Pipe* File::pipe() const {
  if (auto* end = std::get_if<PipeEnd>(&open_)) {
    return end->pipe.get();
  }
  return nullptr;
}

bool File::pipe_write_end() const {
  if (auto* end = std::get_if<PipeEnd>(&open_)) {
    return end->write_end;
  }
  return false;
}

uint16_t File::poll(uint16_t events) const {
  if (auto* end = std::get_if<PipeEnd>(&open_)) {
    return end->pipe->poll(end->write_end, events);
  }
  if (auto* efd = std::get_if<std::unique_ptr<EventFd>>(&open_)) {
    return (*efd)->poll(events);
  }
  if (auto* tfd = std::get_if<std::unique_ptr<TimerFd>>(&open_)) {
    return (*tfd)->poll(events);
  }
  if (std::holds_alternative<std::unique_ptr<Epoll>>(open_)) {
    return 0; /* epoll fd is not itself pollable yet */
  }
  auto* vnode = std::get_if<KRefPtr<Vnode>>(&open_);
  if (vnode == nullptr || !*vnode) {
    return DAVEOS_POLLNVAL;
  }
  uint16_t rev = 0;
  int acc = flags_ & VFS_O_ACCMODE;
  if ((*vnode)->kind() == VnodeKind::Console) {
    if ((events & DAVEOS_POLLOUT) != 0 && acc != VFS_O_RDONLY) {
      rev |= DAVEOS_POLLOUT;
    }
    return rev;
  }
  if ((*vnode)->kind() == VnodeKind::Reg) {
    if ((events & DAVEOS_POLLIN) != 0 && acc != VFS_O_WRONLY &&
        offset_ < (*vnode)->size()) {
      rev |= DAVEOS_POLLIN;
    }
    if ((events & DAVEOS_POLLIN) != 0 && acc != VFS_O_WRONLY &&
        offset_ >= (*vnode)->size()) {
      rev |= DAVEOS_POLLHUP; /* EOF */
    }
  }
  return rev;
}

void File::poll_subscribe(PollWaiter* w) {
  if (auto* end = std::get_if<PipeEnd>(&open_)) {
    end->pipe->poll_subscribe(w);
    return;
  }
  if (auto* efd = std::get_if<std::unique_ptr<EventFd>>(&open_)) {
    (*efd)->poll_subscribe(w);
    return;
  }
  if (auto* tfd = std::get_if<std::unique_ptr<TimerFd>>(&open_)) {
    (*tfd)->poll_subscribe(w);
    return;
  }
  /* Vnode/console/epoll: no async wait queue; leave waiter unsignaled. */
}

void File::poll_unsubscribe(PollWaiter* w) {
  if (auto* end = std::get_if<PipeEnd>(&open_)) {
    end->pipe->poll_unsubscribe(w);
    return;
  }
  if (auto* efd = std::get_if<std::unique_ptr<EventFd>>(&open_)) {
    (*efd)->poll_unsubscribe(w);
    return;
  }
  if (auto* tfd = std::get_if<std::unique_ptr<TimerFd>>(&open_)) {
    (*tfd)->poll_unsubscribe(w);
    return;
  }
}

KResult<int64_t> File::read(uintptr_t user_buf, size_t len) {
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_WRONLY) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0) {
    return int64_t{0};
  }
  if (auto* end = std::get_if<PipeEnd>(&open_)) {
    return end->pipe->read(user_buf, len);
  }
  if (auto* efd = std::get_if<std::unique_ptr<EventFd>>(&open_)) {
    return (*efd)->read(user_buf, len);
  }
  if (auto* tfd = std::get_if<std::unique_ptr<TimerFd>>(&open_)) {
    return (*tfd)->read(user_buf, len);
  }
  if (std::holds_alternative<std::unique_ptr<Epoll>>(open_)) {
    return kerr_t<int64_t>(KError::Inval);
  }
  auto* vnode = std::get_if<KRefPtr<Vnode>>(&open_);
  if (vnode == nullptr || !*vnode) {
    return kerr_t<int64_t>(KError::Inval);
  }

  if ((*vnode)->kind() == VnodeKind::Console) {
    return int64_t{0}; /* no keyboard input yet */
  }
  if ((*vnode)->kind() != VnodeKind::Reg || (*vnode)->data() == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (offset_ >= (*vnode)->size()) {
    return int64_t{0};
  }
  size_t avail = (*vnode)->size() - offset_;
  size_t n = len < avail ? len : avail;
  auto bytes = (*vnode)->bytes().subspan(offset_, n);
  if (!UAccess::copyout(user_buf, bytes.data(), bytes.size())) {
    return kerr_t<int64_t>(KError::Fault);
  }
  offset_ += n;
  return static_cast<int64_t>(n);
}

KResult<int64_t> File::write(uintptr_t user_buf, size_t len) {
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_RDONLY) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0) {
    return int64_t{0};
  }
  if (auto* end = std::get_if<PipeEnd>(&open_)) {
    return end->pipe->write(user_buf, len);
  }
  if (auto* efd = std::get_if<std::unique_ptr<EventFd>>(&open_)) {
    return (*efd)->write(user_buf, len);
  }
  if (std::holds_alternative<std::unique_ptr<TimerFd>>(open_) ||
      std::holds_alternative<std::unique_ptr<Epoll>>(open_)) {
    return kerr_t<int64_t>(KError::Inval);
  }
  auto* vnode = std::get_if<KRefPtr<Vnode>>(&open_);
  if (vnode == nullptr || !*vnode) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if ((*vnode)->kind() == VnodeKind::Reg) {
    auto n = (*vnode)->write_at(offset_, user_buf, len);
    if (n) {
      offset_ += static_cast<size_t>(*n);
    }
    return n;
  }
  if ((*vnode)->kind() != VnodeKind::Console) {
    return kerr_t<int64_t>(KError::Inval);
  }

  char tmp[128];
  size_t done = 0;
  while (done < len) {
    size_t chunk = len - done;
    if (chunk > sizeof(tmp)) {
      chunk = sizeof(tmp);
    }
    if (!UAccess::copyin(tmp, user_buf + done, chunk)) {
      return kerr_t<int64_t>(KError::Fault);
    }
    uart.write(tmp, chunk);
    done += chunk;
  }
  return static_cast<int64_t>(len);
}

KRefPtr<Vnode> Vfs::add(VnodeKind kind, std::string_view name, const void* data,
                        size_t size) {
  if (nodes_.size() >= nodes_.capacity()) {
    return {};
  }
  auto vn = Vnode::create(kind, name, data, size);
  if (!vn) {
    return {};
  }
  nodes_.push_back(vn);
  return vn;
}

void Vfs::init() {
  nodes_.clear();
  console_ = add(VnodeKind::Console, "console", nullptr, 0);
  add(VnodeKind::Reg, "msg", k_msg, sizeof(k_msg) - 1u);

  size_t n = UserImages::count();
  for (size_t i = 0; i < n; i++) {
    const UserImage* img = UserImages::at(i);
    if (img != nullptr) {
      add(VnodeKind::Reg, img->name, img->data, img->len);
    }
  }
}

KRefPtr<Vnode> Vfs::lookup(std::string_view path) const {
  std::string_view name = path_basename(path);
  if (name.empty()) {
    return {};
  }
  for (const auto& node : nodes_) {
    if (node && node->name() == name) {
      return node;
    }
  }
  return {};
}

KResult<KRefPtr<Vnode>> Vfs::create_file(std::string_view path) {
  std::string_view name = path_basename(path);
  if (name.empty() || name.size() >= VFS_NAME_MAX) {
    return kerr_t<KRefPtr<Vnode>>(KError::Inval);
  }
  if (lookup(name)) {
    return kerr_t<KRefPtr<Vnode>>(KError::Exist);
  }
  auto vn = add(VnodeKind::Reg, name, nullptr, 0);
  if (!vn) {
    return kerr_t<KRefPtr<Vnode>>(KError::Nomem);
  }
  return vn;
}

Vfs vfs;

void FdTable::clear() { fds_.clear(); }

int FdTable::alloc_fd() {
  for (size_t i = 0; i < fds_.size(); i++) {
    if (!fds_[i]) {
      return static_cast<int>(i);
    }
  }
  if (!fds_.try_emplace_back()) {
    return -1; /* VFS_MAX_FDS exhausted */
  }
  return static_cast<int>(fds_.size() - 1);
}

File* FdTable::get(int fd) const {
  if (fd < 0 || static_cast<size_t>(fd) >= fds_.size()) {
    return nullptr;
  }
  return fds_[static_cast<size_t>(fd)].get();
}

KStatus FdTable::init_stdio() {
  clear();
  auto con = vfs.console();
  if (!con) {
    return kerr(KError::NotFound);
  }
  fds_.assign(3, KRefPtr<File>{});
  for (int fd = 0; fd < 3; fd++) {
    int flags = (fd == 0) ? VFS_O_RDONLY : VFS_O_WRONLY;
    auto f = File::open(con, flags);
    if (!f) {
      clear();
      return kerr(KError::Nomem);
    }
    fds_[static_cast<size_t>(fd)] = std::move(f);
  }
  return kok();
}

KStatus FdTable::clone_from(const FdTable& src) {
  clear();
  fds_.resize(src.fds_.size());
  for (size_t i = 0; i < src.fds_.size(); i++) {
    if (src.fds_[i]) {
      fds_[i] = src.fds_[i]; /* copy bumps File ref */
    }
  }
  return kok();
}

KResult<int> FdTable::open(std::string_view path, int flags) {
  auto vn = vfs.lookup(path);
  if (!vn) {
    if ((flags & VFS_O_CREAT) == 0) {
      return kerr_t<int>(KError::NotFound);
    }
    auto created = vfs.create_file(path);
    if (!created) {
      return kerr_t<int>(created.error());
    }
    vn = *created;
  } else if ((flags & (VFS_O_CREAT | VFS_O_EXCL)) ==
             (VFS_O_CREAT | VFS_O_EXCL)) {
    return kerr_t<int>(KError::Exist);
  }
  if ((flags & VFS_O_TRUNC) != 0 && vn->kind() == VnodeKind::Reg) {
    vn->truncate();
  }
  int fd = alloc_fd();
  if (fd < 0) {
    return kerr_t<int>(KError::Nomem);
  }
  auto f = File::open(std::move(vn), flags);
  if (!f) {
    return kerr_t<int>(KError::Inval);
  }
  fds_[static_cast<size_t>(fd)] = std::move(f);
  return fd;
}

KStatus FdTable::close(int fd) {
  if (get(fd) == nullptr) {
    return kerr(KError::Inval);
  }
  fds_[static_cast<size_t>(fd)].reset();
  return kok();
}

KResult<int64_t> FdTable::read(int fd, uintptr_t user_buf, size_t len) {
  File* f = get(fd);
  if (f == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return f->read(user_buf, len);
}

KResult<int64_t> FdTable::write(int fd, uintptr_t user_buf, size_t len) {
  File* f = get(fd);
  if (f == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return f->write(user_buf, len);
}

KStatus FdTable::pipe(uintptr_t user_fds) {
  auto pipe = Pipe::create();
  if (!pipe) {
    return kerr(KError::Nomem);
  }
  auto r = File::open_pipe(pipe, false);
  auto w = File::open_pipe(pipe, true);
  if (!r || !w) {
    r.reset();
    w.reset();
    return kerr(KError::Nomem);
  }

  int fd0 = alloc_fd();
  if (fd0 < 0) {
    r.reset();
    w.reset();
    return kerr(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd0)] = std::move(r);

  int fd1 = alloc_fd();
  if (fd1 < 0) {
    fds_[static_cast<size_t>(fd0)].reset();
    w.reset();
    return kerr(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd1)] = std::move(w);

  int out[2] = {fd0, fd1};
  if (!UAccess::copyout(user_fds, out, sizeof(out))) {
    fds_[static_cast<size_t>(fd0)].reset();
    fds_[static_cast<size_t>(fd1)].reset();
    return kerr(KError::Fault);
  }
  return kok();
}

KResult<int> FdTable::eventfd(uint64_t initval, uint32_t flags) {
  auto owned = EventFd::create(initval, flags);
  if (!owned) {
    return kerr_t<int>(KError::Inval);
  }
  auto f = File::open_eventfd(std::move(owned));
  if (!f) {
    return kerr_t<int>(KError::Nomem);
  }
  int fd = alloc_fd();
  if (fd < 0) {
    f.reset();
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd)] = std::move(f);
  return fd;
}

KResult<int> FdTable::timerfd_create(int clockid, uint32_t flags) {
  auto owned = TimerFd::create(clockid, flags);
  if (!owned) {
    return kerr_t<int>(KError::Inval);
  }
  auto f = File::open_timerfd(std::move(owned));
  if (!f) {
    return kerr_t<int>(KError::Nomem);
  }
  int fd = alloc_fd();
  if (fd < 0) {
    f.reset();
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd)] = std::move(f);
  return fd;
}

KStatus FdTable::timerfd_settime(int fd, int flags, uintptr_t new_uaddr,
                                 uintptr_t old_uaddr) {
  File* f = get(fd);
  if (f == nullptr || f->timerfd() == nullptr || new_uaddr == 0) {
    return kerr(KError::Inval);
  }
  DaveItimerspec neu{};
  if (!UAccess::copyin(&neu, new_uaddr, sizeof(neu))) {
    return kerr(KError::Fault);
  }
  DaveItimerspec old{};
  DaveItimerspec* old_ptr = old_uaddr != 0 ? &old : nullptr;
  if (auto st = f->timerfd()->settime(flags, neu, old_ptr); !st) {
    return st;
  }
  if (old_uaddr != 0) {
    if (!UAccess::copyout(old_uaddr, &old, sizeof(old))) {
      return kerr(KError::Fault);
    }
  }
  return kok();
}

KStatus FdTable::timerfd_gettime(int fd, uintptr_t curr_uaddr) {
  File* f = get(fd);
  if (f == nullptr || f->timerfd() == nullptr || curr_uaddr == 0) {
    return kerr(KError::Inval);
  }
  DaveItimerspec cur{};
  if (auto st = f->timerfd()->gettime(&cur); !st) {
    return st;
  }
  if (!UAccess::copyout(curr_uaddr, &cur, sizeof(cur))) {
    return kerr(KError::Fault);
  }
  return kok();
}

int FdTable::poll_once(DavePollFd* fds, unsigned nfds) {
  int nready = 0;
  for (unsigned i = 0; i < nfds; i++) {
    fds[i].revents = 0;
    if (fds[i].fd < 0) {
      continue;
    }
    File* f = get(fds[i].fd);
    if (f == nullptr) {
      fds[i].revents = static_cast<int16_t>(DAVEOS_POLLNVAL);
      nready++;
      continue;
    }
    uint16_t got = f->poll(static_cast<uint16_t>(fds[i].events));
    fds[i].revents = static_cast<int16_t>(got);
    if (got != 0) {
      nready++;
    }
  }
  return nready;
}

KResult<int> FdTable::poll(uintptr_t ufds, unsigned nfds, int timeout_ms) {
  if (nfds > DAVEOS_POLL_MAX || (nfds > 0 && ufds == 0)) {
    return kerr_t<int>(KError::Inval);
  }
  DavePollFd local[DAVEOS_POLL_MAX];
  if (nfds > 0) {
    if (!UAccess::copyin(local, ufds, nfds * sizeof(DavePollFd))) {
      return kerr_t<int>(KError::Fault);
    }
  }

  const bool wait_forever = timeout_ms < 0;
  uint32_t deadline = 0;
  if (!wait_forever && timeout_ms > 0) {
    uint32_t ticks_wait =
        static_cast<uint32_t>((timeout_ms + static_cast<int>(k_ms_per_tick) - 1) /
                              static_cast<int>(k_ms_per_tick));
    if (ticks_wait == 0) {
      ticks_wait = 1;
    }
    deadline = scheduler.ticks + ticks_wait;
  }

  for (;;) {
    int nready = poll_once(local, nfds);
    if (nready > 0 || timeout_ms == 0) {
      if (nfds > 0 &&
          !UAccess::copyout(ufds, local, nfds * sizeof(DavePollFd))) {
        return kerr_t<int>(KError::Fault);
      }
      return nready;
    }
    if (!wait_forever && scheduler.ticks >= deadline) {
      if (nfds > 0 &&
          !UAccess::copyout(ufds, local, nfds * sizeof(DavePollFd))) {
        return kerr_t<int>(KError::Fault);
      }
      return 0;
    }

    PollWaiter waiters[DAVEOS_POLL_MAX]{};
    for (unsigned i = 0; i < nfds; i++) {
      waiters[i].thread = scheduler.current;
      File* f = local[i].fd >= 0 ? get(local[i].fd) : nullptr;
      if (f != nullptr) {
        f->poll_subscribe(&waiters[i]);
      }
    }
    nready = poll_once(local, nfds);
    if (nready == 0 && !any_waiter_signaled(waiters, nfds)) {
      poll_park(waiters, nfds, deadline, wait_forever);
    }
    for (unsigned i = 0; i < nfds; i++) {
      File* f = local[i].fd >= 0 ? get(local[i].fd) : nullptr;
      if (f != nullptr) {
        f->poll_unsubscribe(&waiters[i]);
      }
    }
  }
}

KResult<int> FdTable::select(int nfds, uintptr_t read_uaddr,
                             uintptr_t write_uaddr, uintptr_t except_uaddr,
                             uintptr_t tv_uaddr) {
  if (nfds < 0 || nfds > static_cast<int>(DAVEOS_FD_SETSIZE)) {
    return kerr_t<int>(KError::Inval);
  }

  DaveFdSet read_set{};
  DaveFdSet write_set{};
  DaveFdSet except_set{};
  if (read_uaddr != 0 &&
      !UAccess::copyin(&read_set, read_uaddr, sizeof(read_set))) {
    return kerr_t<int>(KError::Fault);
  }
  if (write_uaddr != 0 &&
      !UAccess::copyin(&write_set, write_uaddr, sizeof(write_set))) {
    return kerr_t<int>(KError::Fault);
  }
  if (except_uaddr != 0 &&
      !UAccess::copyin(&except_set, except_uaddr, sizeof(except_set))) {
    return kerr_t<int>(KError::Fault);
  }

  int timeout_ms = -1;
  if (tv_uaddr != 0) {
    DaveTimeval tv{};
    if (!UAccess::copyin(&tv, tv_uaddr, sizeof(tv))) {
      return kerr_t<int>(KError::Fault);
    }
    if (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec >= 1000000) {
      return kerr_t<int>(KError::Inval);
    }
    int64_t ms = tv.tv_sec * 1000 + tv.tv_usec / 1000;
    if (ms > 0x7fffffff) {
      ms = 0x7fffffff;
    }
    timeout_ms = static_cast<int>(ms);
  }

  DavePollFd local[DAVEOS_POLL_MAX];
  unsigned n = 0;
  for (int fd = 0; fd < nfds && n < DAVEOS_POLL_MAX; fd++) {
    uint64_t bit = uint64_t{1} << fd;
    uint16_t ev = 0;
    if (read_uaddr != 0 && (read_set.mask & bit) != 0) {
      ev |= DAVEOS_POLLIN;
    }
    if (write_uaddr != 0 && (write_set.mask & bit) != 0) {
      ev |= DAVEOS_POLLOUT;
    }
    if (except_uaddr != 0 && (except_set.mask & bit) != 0) {
      ev |= DAVEOS_POLLERR;
    }
    if (ev == 0) {
      continue;
    }
    local[n].fd = fd;
    local[n].events = static_cast<int16_t>(ev);
    local[n].revents = 0;
    n++;
  }

  const bool wait_forever = timeout_ms < 0;
  uint32_t deadline = 0;
  if (!wait_forever && timeout_ms > 0) {
    uint32_t ticks_wait =
        static_cast<uint32_t>((timeout_ms + static_cast<int>(k_ms_per_tick) - 1) /
                              static_cast<int>(k_ms_per_tick));
    if (ticks_wait == 0) {
      ticks_wait = 1;
    }
    deadline = scheduler.ticks + ticks_wait;
  }

  int nready = 0;
  for (;;) {
    nready = poll_once(local, n);
    if (nready > 0 || timeout_ms == 0) {
      break;
    }
    if (!wait_forever && scheduler.ticks >= deadline) {
      nready = 0;
      break;
    }

    PollWaiter waiters[DAVEOS_POLL_MAX]{};
    for (unsigned i = 0; i < n; i++) {
      waiters[i].thread = scheduler.current;
      File* f = local[i].fd >= 0 ? get(local[i].fd) : nullptr;
      if (f != nullptr) {
        f->poll_subscribe(&waiters[i]);
      }
    }
    nready = poll_once(local, n);
    if (nready > 0) {
      for (unsigned i = 0; i < n; i++) {
        File* f = local[i].fd >= 0 ? get(local[i].fd) : nullptr;
        if (f != nullptr) {
          f->poll_unsubscribe(&waiters[i]);
        }
      }
      break;
    }
    if (!any_waiter_signaled(waiters, n)) {
      poll_park(waiters, n, deadline, wait_forever);
    }
    for (unsigned i = 0; i < n; i++) {
      File* f = local[i].fd >= 0 ? get(local[i].fd) : nullptr;
      if (f != nullptr) {
        f->poll_unsubscribe(&waiters[i]);
      }
    }
  }

  DaveFdSet out_read{};
  DaveFdSet out_write{};
  DaveFdSet out_except{};
  int count = 0;
  for (unsigned i = 0; i < n; i++) {
    uint16_t rev = static_cast<uint16_t>(local[i].revents);
    if (rev == 0) {
      continue;
    }
    uint64_t bit = uint64_t{1} << local[i].fd;
    if ((rev & (DAVEOS_POLLIN | DAVEOS_POLLHUP | DAVEOS_POLLNVAL)) != 0) {
      out_read.mask |= bit;
      count++;
    }
    if ((rev & DAVEOS_POLLOUT) != 0) {
      out_write.mask |= bit;
      count++;
    }
    if ((rev & (DAVEOS_POLLERR | DAVEOS_POLLNVAL)) != 0) {
      out_except.mask |= bit;
      count++;
    }
  }

  if (read_uaddr != 0 &&
      !UAccess::copyout(read_uaddr, &out_read, sizeof(out_read))) {
    return kerr_t<int>(KError::Fault);
  }
  if (write_uaddr != 0 &&
      !UAccess::copyout(write_uaddr, &out_write, sizeof(out_write))) {
    return kerr_t<int>(KError::Fault);
  }
  if (except_uaddr != 0 &&
      !UAccess::copyout(except_uaddr, &out_except, sizeof(out_except))) {
    return kerr_t<int>(KError::Fault);
  }
  return nready > 0 ? count : 0;
}

KResult<int> FdTable::epoll_create1(uint32_t flags) {
  if (flags != 0) {
    return kerr_t<int>(KError::Inval); /* CLOEXEC unused */
  }
  auto owned = Epoll::create();
  if (!owned) {
    return kerr_t<int>(KError::Nomem);
  }
  auto f = File::open_epoll(std::move(owned));
  if (!f) {
    return kerr_t<int>(KError::Nomem);
  }
  int fd = alloc_fd();
  if (fd < 0) {
    f.reset();
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd)] = std::move(f);
  return fd;
}

KStatus FdTable::epoll_ctl(int epfd, int op, int fd, uintptr_t event_uaddr) {
  File* epfile = get(epfd);
  Epoll* ep = epfile != nullptr ? epfile->epoll() : nullptr;
  if (ep == nullptr) {
    return kerr(KError::Inval);
  }
  File* target = get(fd);
  if (target == nullptr || target->epoll() != nullptr) {
    return kerr(KError::Inval); /* no nesting / bad fd */
  }

  if (op == DAVEOS_EPOLL_CTL_DEL) {
    return ep->del(target);
  }

  if (event_uaddr == 0) {
    return kerr(KError::Inval);
  }
  DaveEpollEvent ev{};
  if (!UAccess::copyin(&ev, event_uaddr, sizeof(ev))) {
    return kerr(KError::Fault);
  }

  if (op == DAVEOS_EPOLL_CTL_ADD) {
    return ep->add(target, ev.events, ev.data);
  }
  if (op == DAVEOS_EPOLL_CTL_MOD) {
    return ep->mod(target, ev.events, ev.data);
  }
  return kerr(KError::Inval);
}

KResult<int> FdTable::adopt_file(File* file) {
  int fd = alloc_fd();
  if (fd < 0) {
    file->put();
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd)] = KRefPtr<File>::adopt(file);
  return fd;
}

KStatus FdTable::sendfd(int pipe_fd, int fd) {
  File* pipe_file = get(pipe_fd);
  File* payload = get(fd);
  if (pipe_file == nullptr || pipe_file->pipe() == nullptr ||
      !pipe_file->pipe_write_end() || payload == nullptr) {
    return kerr(KError::Inval);
  }
  return pipe_file->pipe()->send_file(payload);
}

KResult<int> FdTable::recvfd(int pipe_fd) {
  File* pipe_file = get(pipe_fd);
  if (pipe_file == nullptr || pipe_file->pipe() == nullptr ||
      pipe_file->pipe_write_end()) {
    return kerr_t<int>(KError::Inval);
  }
  auto got = pipe_file->pipe()->recv_file();
  if (!got) {
    if (got.error() == KError::NotFound) {
      return kerr_t<int>(KError::NotFound);
    }
    return kerr_t<int>(got.error());
  }
  return adopt_file(*got);
}

KResult<int> FdTable::epoll_wait(int epfd, uintptr_t events_uaddr, int maxevents,
                                 int timeout_ms) {
  File* epfile = get(epfd);
  Epoll* ep = epfile != nullptr ? epfile->epoll() : nullptr;
  if (ep == nullptr || maxevents <= 0 || maxevents > static_cast<int>(DAVEOS_EPOLL_MAX) ||
      events_uaddr == 0) {
    return kerr_t<int>(KError::Inval);
  }

  DaveEpollEvent local[DAVEOS_EPOLL_MAX];
  const bool wait_forever = timeout_ms < 0;
  uint32_t deadline = 0;
  if (!wait_forever && timeout_ms > 0) {
    uint32_t ticks_wait =
        static_cast<uint32_t>((timeout_ms + static_cast<int>(k_ms_per_tick) - 1) /
                              static_cast<int>(k_ms_per_tick));
    if (ticks_wait == 0) {
      ticks_wait = 1;
    }
    deadline = scheduler.ticks + ticks_wait;
  }

  for (;;) {
    int n = ep->gather(local, maxevents);
    if (n > 0 || timeout_ms == 0) {
      if (n > 0 &&
          !UAccess::copyout(events_uaddr, local,
                            static_cast<size_t>(n) * sizeof(DaveEpollEvent))) {
        return kerr_t<int>(KError::Fault);
      }
      return n;
    }
    if (!wait_forever && scheduler.ticks >= deadline) {
      return 0;
    }

    const size_t nitems = ep->nitems();
    PollWaiter waiters[DAVEOS_EPOLL_MAX]{};
    if (nitems > 0) {
      ep->poll_subscribe_all(waiters);
    }
    n = ep->gather(local, maxevents);
    if (n > 0) {
      if (nitems > 0) {
        ep->poll_unsubscribe_all(waiters);
      }
      if (!UAccess::copyout(events_uaddr, local,
                            static_cast<size_t>(n) * sizeof(DaveEpollEvent))) {
        return kerr_t<int>(KError::Fault);
      }
      return n;
    }
    if (!any_waiter_signaled(waiters, nitems)) {
      poll_park(waiters, nitems, deadline, wait_forever);
    }
    if (nitems > 0) {
      ep->poll_unsubscribe_all(waiters);
    }
  }
}
