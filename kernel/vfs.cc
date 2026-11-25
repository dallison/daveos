#include "vfs.h"

#include "irqsave.h"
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
  if (name.empty()) {
    return {};
  }
  Vnode* vn = new (std::nothrow) Vnode();
  if (vn == nullptr) {
    return {};
  }
  vn->kind_ = kind;
  vn->ref_ = 1;
  vn->data_ = static_cast<const uint8_t*>(data);
  vn->size_ = size;
  vn->name_.assign(name.data(), name.size());
  return KRefPtr<Vnode>::adopt(vn);
}

void Vnode::ref() { ref_++; }

void Vnode::put() {
  ref_--;
  if (ref_ <= 0) {
    delete this;
  }
}

KRefPtr<Pipe> Pipe::create(size_t capacity) {
  if (capacity == 0 || capacity > PIPE_CAP_MAX) {
    return {};
  }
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

void Pipe::finish_reader(int64_t result) {
  Thread* t = nullptr;
  {
    IrqSave lock;
    if (reader_wait_ == nullptr) {
      return;
    }
    t = reader_wait_;
    reader_wait_ = nullptr;
    reader_proc_ = nullptr;
    reader_buf_ = 0;
    reader_len_ = 0;
    if (t->sp != nullptr) {
      t->sp->x[0] = static_cast<uint64_t>(result);
    }
  }
  scheduler.wake(t);
}

void Pipe::finish_writer(int64_t result) {
  Thread* t = nullptr;
  {
    IrqSave lock;
    if (writer_wait_ == nullptr) {
      return;
    }
    t = writer_wait_;
    writer_wait_ = nullptr;
    writer_proc_ = nullptr;
    writer_buf_ = 0;
    writer_len_ = 0;
    if (t->sp != nullptr) {
      t->sp->x[0] = static_cast<uint64_t>(result);
    }
  }
  scheduler.wake(t);
}

KResult<int64_t> Pipe::copy_out(uintptr_t user_buf, size_t len) {
  IrqSave lock;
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
  IrqSave lock;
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

void Pipe::try_complete_reader() {
  IrqSave lock;
  if (reader_wait_ == nullptr) {
    return;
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
    return; /* still empty; keep waiting */
  }
  restore_as(saved);
  finish_reader(n);
}

void Pipe::try_complete_writer() {
  IrqSave lock;
  if (writer_wait_ == nullptr) {
    return;
  }
  if (nreaders_ == 0) {
    finish_writer(-1);
    return;
  }
  Process* saved = Process::current;
  activate_proc(writer_proc_);
  auto got = copy_in(writer_buf_, writer_len_);
  restore_as(saved);
  if (!got) {
    finish_writer(-1);
    return;
  }
  if (*got == 0) {
    return; /* still full; keep waiting */
  }
  finish_writer(*got);
  try_complete_reader();
}

void Pipe::attach_reader() {
  IrqSave lock;
  nreaders_++;
}

void Pipe::attach_writer() {
  IrqSave lock;
  nwriters_++;
}

void Pipe::detach_reader() {
  bool wake_epipe = false;
  {
    IrqSave lock;
    if (nreaders_ > 0) {
      nreaders_--;
    }
    wake_epipe = (nreaders_ == 0);
  }
  if (wake_epipe) {
    finish_writer(-1); /* EPIPE */
  }
}

void Pipe::detach_writer() {
  bool wake_eof = false;
  {
    IrqSave lock;
    if (nwriters_ > 0) {
      nwriters_--;
    }
    wake_eof = (nwriters_ == 0);
  }
  if (wake_eof) {
    try_complete_reader(); /* EOF for blocked readers */
  }
}

KResult<int64_t> Pipe::read(uintptr_t user_buf, size_t len) {
  if (len == 0) {
    return int64_t{0};
  }
  IrqSave lock;
  if (used_ > 0) {
    auto n = copy_out(user_buf, len);
    if (n && *n > 0) {
      try_complete_writer();
    }
    return n;
  }
  if (nwriters_ == 0) {
    return int64_t{0};
  }
  if (reader_wait_ != nullptr || scheduler.current == nullptr ||
      Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Again);
  }
  reader_wait_ = scheduler.current;
  reader_proc_ = Process::current;
  reader_buf_ = user_buf;
  reader_len_ = len;
  scheduler.current->state = THREAD_WAITING;
  return kerr_t<int64_t>(KError::IoBlock);
}

KResult<int64_t> Pipe::write(uintptr_t user_buf, size_t len) {
  if (len == 0) {
    return int64_t{0};
  }
  IrqSave lock;
  if (nreaders_ == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  auto n = copy_in(user_buf, len);
  if (!n) {
    return n;
  }
  if (*n > 0) {
    try_complete_reader();
    return n;
  }
  if (writer_wait_ != nullptr || scheduler.current == nullptr ||
      Process::current == nullptr) {
    return kerr_t<int64_t>(KError::Again);
  }
  writer_wait_ = scheduler.current;
  writer_proc_ = Process::current;
  writer_buf_ = user_buf;
  writer_len_ = len;
  scheduler.current->state = THREAD_WAITING;
  return kerr_t<int64_t>(KError::IoBlock);
}

KRefPtr<File> File::open(KRefPtr<Vnode> vnode, int flags) {
  if (!vnode) {
    return {};
  }
  int acc = flags & VFS_O_ACCMODE;
  if (vnode->kind() == VnodeKind::Reg && acc != VFS_O_RDONLY) {
    return {};
  }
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
  if (!pipe) {
    return {};
  }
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
  if (!efd) {
    return {};
  }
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
  if (!tfd) {
    return {};
  }
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::move(tfd);
  f->flags_ = VFS_O_RDONLY;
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
  if (std::holds_alternative<std::unique_ptr<TimerFd>>(open_)) {
    return kerr_t<int64_t>(KError::Inval);
  }
  auto* vnode = std::get_if<KRefPtr<Vnode>>(&open_);
  if (vnode == nullptr || !*vnode) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if ((*vnode)->kind() != VnodeKind::Console) {
    return kerr_t<int64_t>(KError::Inval); /* ramfs is read-only */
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

Vfs vfs;

void FdTable::clear() { fds_.clear(); }

int FdTable::alloc_fd() {
  for (size_t i = 0; i < fds_.size(); i++) {
    if (!fds_[i]) {
      return static_cast<int>(i);
    }
  }
  fds_.emplace_back();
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
    return kerr_t<int>(KError::NotFound);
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
