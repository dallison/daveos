#include "fifo.h"

#include "daveos_syscalls.h"
#include "device.h"
#include "file.h"
#include "pipe.h"
#include "process.h"
#include "sched.h"
#include "thread.h"
#include "uaccess.h"
#include "vfs.h"

#include <memory>
#include <new>

namespace {

class FifoDevice final : public Device {
 public:
  FifoDevice(KRefPtr<Vnode> vn, KRefPtr<Pipe> pipe, bool read_end,
             bool write_end)
      : vn_(std::move(vn)),
        pipe_(std::move(pipe)),
        read_end_(read_end),
        write_end_(write_end) {
    if (read_end_ && pipe_) {
      pipe_->attach_reader();
    }
    if (write_end_ && pipe_) {
      pipe_->attach_writer();
    }
  }

  ~FifoDevice() override {
    if (pipe_) {
      if (read_end_) {
        pipe_->detach_reader();
      }
      if (write_end_) {
        pipe_->detach_writer();
      }
    }
    if (vn_ && vn_->fifo() != nullptr) {
      vn_->fifo()->close_end(read_end_, write_end_);
    }
  }

  [[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len) override {
    if (!read_end_ || !pipe_) {
      return kerr_t<int64_t>(KError::Inval);
    }
    return pipe_->read(user_buf, len);
  }

  [[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len) override {
    if (!write_end_ || !pipe_) {
      return kerr_t<int64_t>(KError::Inval);
    }
    return pipe_->write(user_buf, len);
  }

  [[nodiscard]] KResult<int64_t> ioctl(unsigned long req,
                                       uintptr_t arg) override {
    if (req == DAVEOS_FIONREAD) {
      if (!pipe_ || arg == 0) {
        return kerr_t<int64_t>(KError::Inval);
      }
      size_t avail = pipe_->readable();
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

  [[nodiscard]] uint16_t poll(uint16_t events) const override {
    if (!pipe_) {
      return DAVEOS_POLLNVAL;
    }
    uint16_t rev = 0;
    if (read_end_) {
      rev = static_cast<uint16_t>(rev | pipe_->poll(false, events));
    }
    if (write_end_) {
      rev = static_cast<uint16_t>(rev | pipe_->poll(true, events));
    }
    return rev;
  }

  void poll_subscribe(PollWaiter& w) override {
    if (pipe_) {
      pipe_->poll_subscribe(w);
    }
  }

  void poll_unsubscribe(PollWaiter& w) override {
    if (pipe_) {
      pipe_->poll_unsubscribe(w);
    }
  }

  [[nodiscard]] uint32_t mode() const override {
    if (vn_) {
      return vn_->mode();
    }
    return VFS_S_IFIFO | 0600;
  }

  [[nodiscard]] Pipe* as_pipe() override { return pipe_.get(); }

 private:
  KRefPtr<Vnode> vn_;
  KRefPtr<Pipe> pipe_;
  bool read_end_ = false;
  bool write_end_ = false;
};

}  // namespace

FifoState::~FifoState() {
  while (waiters_ != nullptr) {
    Waiter* w = waiters_;
    waiters_ = w->next;
    delete w;
  }
}

int64_t FifoState::begin_open(int flags, KRefPtr<Pipe>* pipe, bool* block,
                              bool* read_end, bool* write_end) {
  const int acc = flags & VFS_O_ACCMODE;
  if (acc != VFS_O_RDONLY && acc != VFS_O_WRONLY && acc != VFS_O_RDWR) {
    return -DAVEOS_EINVAL;
  }
  const bool rd = acc != VFS_O_WRONLY;
  const bool wr = acc != VFS_O_RDONLY;
  const bool nonblock = (flags & VFS_O_NONBLOCK) != 0;

  bool need_pipe = false;
  {
    MutexGuard g(lock_);
    if (wr && !rd && readers_ == 0 && nonblock) {
      return -DAVEOS_ENXIO;
    }
    need_pipe = !pipe_;
  }
  /*
   * Subspace pipe setup takes the channel mutex and can yield. Doing that
   * while this FIFO lock is held lets the peer block on the lock, and the
   * unlock then runs the peer before this opener has queued — the peer
   * finishes and closes, and this open waits forever.
   */
  KRefPtr<Pipe> created;
  if (need_pipe) {
    created = Pipe::create_user();
  }
  MutexGuard g(lock_);
  if (wr && !rd && readers_ == 0 && nonblock) {
    return -DAVEOS_ENXIO;
  }
  if (!pipe_) {
    if (!created) {
      return -DAVEOS_ENOMEM;
    }
    pipe_ = std::move(created);
  }
  bool wait = false;
  if (rd && !wr && writers_ == 0 && !nonblock) {
    wait = true;
  } else if (wr && !rd && readers_ == 0) {
    wait = true;
  }
  if (rd) {
    readers_++;
  }
  if (wr) {
    writers_++;
  }
  *pipe = pipe_;
  *block = wait;
  *read_end = rd;
  *write_end = wr;
  return 0;
}

void FifoState::wake() {
  Waiter* ready = nullptr;
  {
    MutexGuard g(lock_);
    Waiter** pp = &waiters_;
    while (*pp != nullptr) {
      Waiter* w = *pp;
      bool go = w->waiting_for_readers ? readers_ > 0 : writers_ > 0;
      if (!go) {
        pp = &w->next;
        continue;
      }
      *pp = w->next;
      w->next = ready;
      ready = w;
    }
  }
  while (ready != nullptr) {
    Waiter* w = ready;
    ready = w->next;
    Thread* t = w->thread;
    int64_t fd = w->fd;
    delete w;
    thread_complete_io(*t, fd);
    scheduler.wake_io(*t);
  }
}

int FifoState::enqueue(Thread* t, int64_t fd, bool waiting_for_readers) {
  MutexGuard g(lock_);
  bool ready = waiting_for_readers ? readers_ > 0 : writers_ > 0;
  if (ready) {
    return 0;
  }
  auto* w = new (std::nothrow) Waiter();
  if (w == nullptr) {
    return -1;
  }
  w->thread = t;
  w->fd = fd;
  w->waiting_for_readers = waiting_for_readers;
  w->next = waiters_;
  waiters_ = w;
  return 1;
}

void FifoState::close_end(bool read_end, bool write_end) {
  MutexGuard g(lock_);
  if (read_end && readers_ > 0) {
    readers_--;
  }
  if (write_end && writers_ > 0) {
    writers_--;
  }
  if (readers_ == 0 && writers_ == 0 && waiters_ == nullptr) {
    pipe_.reset();
  }
}

bool FifoState::cancel_open(Thread* t, void* ctx, int64_t* partial) {
  if (partial != nullptr) {
    *partial = -1;
  }
  auto* self = static_cast<FifoState*>(ctx);
  if (self == nullptr || t == nullptr) {
    return false;
  }
  int fd = -1;
  {
    MutexGuard g(self->lock_);
    Waiter** pp = &self->waiters_;
    while (*pp != nullptr) {
      if ((*pp)->thread == t) {
        Waiter* w = *pp;
        *pp = w->next;
        fd = static_cast<int>(w->fd);
        delete w;
        break;
      }
      pp = &(*pp)->next;
    }
  }
  if (fd < 0) {
    return false;
  }
  if (Process::current != nullptr) {
    (void)Process::current->fds.close(fd);
  }
  return true;
}

KRefPtr<File> fifo_make_file(KRefPtr<Vnode> vn, KRefPtr<Pipe> pipe, bool read_end,
                             bool write_end, int flags) {
  auto* dev = new (std::nothrow) FifoDevice(std::move(vn), std::move(pipe),
                                            read_end, write_end);
  if (dev == nullptr) {
    return {};
  }
  return File::adopt_device(std::unique_ptr<Device>(dev), flags);
}
