#include "vfs.h"

#include "davefs.h"
#include "daveos_syscalls.h"
#include "eventfd.h"
#include "irqsave.h"
#include "mutex.h"
#include "pmm.h"
#include "process.h"
#include "thread.h"
#include "timerfd.h"
#include "uaccess.h"
#include "uart.h"
#include "unixsock.h"
#include "userimg.h"
#include "vmm.h"

#include <new>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace {

constexpr uint32_t k_ms_per_tick = 10;

int64_t vfs_now_ns() {
  /* scheduler tick = 10 ms. */
  return static_cast<int64_t>(scheduler.ticks) * 10000000LL;
}

uint32_t default_mode(VnodeKind kind) {
  switch (kind) {
    case VnodeKind::Dir:
      return VFS_S_IFDIR | 0755;
    case VnodeKind::Console:
      return VFS_S_IFCHR | 0666;
    case VnodeKind::Block:
      return VFS_S_IFBLK | 0666;
    case VnodeKind::Symlink:
      return VFS_S_IFLNK | 0777;
    case VnodeKind::Sock:
      return VFS_S_IFSOCK | 0755;
    case VnodeKind::Reg:
    default:
      return VFS_S_IFREG | 0644;
  }
}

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

/* Strip leading '/' so "a/b", "/a/b", and "///a/b" share the same walk. */
std::string_view path_skip_slashes(std::string_view path) {
  while (!path.empty() && path.front() == '/') {
    path.remove_prefix(1);
  }
  return path;
}

std::string_view path_next_component(std::string_view* path) {
  *path = path_skip_slashes(*path);
  if (path->empty()) {
    return {};
  }
  size_t slash = path->find('/');
  std::string_view comp;
  if (slash == std::string_view::npos) {
    comp = *path;
    *path = {};
  } else {
    comp = path->substr(0, slash);
    *path = path->substr(slash + 1);
  }
  return comp;
}

}  // namespace

KRefPtr<Vnode> Vnode::create(VnodeKind kind, std::string_view name,
                             const void* data, size_t size) {
  if (name.size() > VFS_COMP_MAX || size > VFS_REG_MAX) {
    return {};
  }
  if (kind == VnodeKind::Symlink) {
    if (data == nullptr || size == 0 || size > VFS_NAME_MAX) {
      return {};
    }
  }
  Vnode* vn = new (std::nothrow) Vnode();
  if (vn == nullptr) {
    return {};
  }
  vn->kind_ = kind;
  vn->ref_ = 1;
  vn->nlink_ = 0;
  vn->mode_ = default_mode(kind);
  int64_t now = vfs_now_ns();
  vn->atime_ns_ = now;
  vn->mtime_ns_ = now;
  vn->ctime_ns_ = now;
  vn->name_.assign(name.data(), name.size());
  if (kind == VnodeKind::Reg || kind == VnodeKind::Symlink) {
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

std::string_view Vnode::target() const {
  if (kind_ != VnodeKind::Symlink || buf_ == nullptr || size_ == 0) {
    return {};
  }
  return {reinterpret_cast<const char*>(buf_.get()), size_};
}

bool Vnode::dir_empty() const {
  return kind_ == VnodeKind::Dir && child_nodes_.empty();
}

KRefPtr<Vnode> Vnode::child_at(size_t i) const {
  if (kind_ != VnodeKind::Dir || i >= child_nodes_.size()) {
    return {};
  }
  return child_nodes_[i];
}

std::string_view Vnode::child_name_at(size_t i) const {
  if (kind_ != VnodeKind::Dir || i >= child_names_.size()) {
    return {};
  }
  return child_names_[i];
}

KRefPtr<Vnode> Vnode::lookup_child(std::string_view name) const {
  if (kind_ != VnodeKind::Dir || name.empty()) {
    return {};
  }
  for (size_t i = 0; i < child_names_.size(); i++) {
    if (child_names_[i] == name && child_nodes_[i]) {
      return child_nodes_[i];
    }
  }
  return {};
}

KStatus Vnode::add_child(std::string_view name, KRefPtr<Vnode> node) {
  if (kind_ != VnodeKind::Dir || !node || name.empty() ||
      name.size() > VFS_COMP_MAX) {
    return kerr(KError::Inval);
  }
  if (lookup_child(name)) {
    return kerr(KError::Exist);
  }
  /* Directories may only have one parent link. */
  if (node->kind() == VnodeKind::Dir && node->parent_ != nullptr) {
    return kerr(KError::Inval);
  }
  child_names_.emplace_back(name);
  child_nodes_.push_back(node);
  if (node->parent_ == nullptr) {
    node->parent_ = this;
    node->name_.assign(name.data(), name.size());
  }
  node->nlink_++;
  return kok();
}

KStatus Vnode::remove_child(std::string_view name) {
  if (kind_ != VnodeKind::Dir || name.empty()) {
    return kerr(KError::Inval);
  }
  for (size_t i = 0; i < child_names_.size(); i++) {
    if (child_names_[i] == name && child_nodes_[i]) {
      KRefPtr<Vnode> child = child_nodes_[i];
      if (child->kind() == VnodeKind::Sock) {
        if (child->unix_listen_ != nullptr) {
          child->unix_listen_->shutdown();
        }
        if (child->unix_dgram_ != nullptr) {
          child->unix_dgram_->unbind_path();
        }
      }
      if (child->nlink_ > 0) {
        child->nlink_--;
      }
      if (child->parent_ == this) {
        child->parent_ = nullptr;
      }
      if (i + 1 < child_names_.size()) {
        child_names_[i] = std::move(child_names_.back());
        child_nodes_[i] = std::move(child_nodes_.back());
      }
      child_names_.pop_back();
      child_nodes_.pop_back();
      return kok();
    }
  }
  return kerr(KError::NotFound);
}

void Vnode::set_permissions(uint32_t mode) {
  mode_ = (mode_ & VFS_S_IFMT) | (mode & 07777u);
  ctime_ns_ = vfs_now_ns();
}

void Vnode::set_mtime_ns(int64_t ns) {
  mtime_ns_ = ns;
  ctime_ns_ = vfs_now_ns();
}

void Vnode::touch() {
  int64_t now = vfs_now_ns();
  mtime_ns_ = now;
  ctime_ns_ = now;
}

void Vnode::fill_status(DaveWireStatus* out) const {
  memset(out, 0, sizeof(*out));
  out->device = 1;
  out->inode = reinterpret_cast<uintptr_t>(this);
  out->hard_link_count = nlink_ == 0 ? 1 : nlink_;
  out->access_time_ns = atime_ns_;
  out->modification_time_ns = mtime_ns_;
  out->status_change_time_ns = ctime_ns_;
  out->mode = mode_;
  if (kind_ == VnodeKind::Dir || kind_ == VnodeKind::Console ||
      kind_ == VnodeKind::Block) {
    out->size = 0;
  } else {
    out->size = size_;
  }
}

Vnode::~Vnode() {
  for (void* page : shm_pages_) {
    if (page != nullptr) {
      pmm.unref(page);
    }
  }
  shm_pages_.clear();
}

void Vnode::truncate() {
  if (kind_ != VnodeKind::Reg) {
    return;
  }
  size_ = 0;
  if (buf_) {
    /* leave capacity; content ignored while size_ == 0 */
  }
  touch();
}

KStatus Vnode::ensure_capacity(size_t n) {
  if (kind_ != VnodeKind::Reg) {
    return kerr(KError::Inval);
  }
  if (!shm_pages_.empty()) {
    return ensure_shm_pages(n);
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

KStatus Vnode::ensure_shm_pages(size_t byte_len) {
  if (kind_ != VnodeKind::Reg) {
    return kerr(KError::Inval);
  }
  if (byte_len > VFS_REG_MAX) {
    return kerr(KError::Nomem);
  }
  size_t need = (byte_len + PAGE_SIZE - 1) / PAGE_SIZE;
  if (need == 0) {
    need = 1; /* at least one page once shared */
  }
  while (shm_pages_.size() < need) {
    auto page = pmm.alloc();
    if (!page) {
      return kerr(KError::Nomem);
    }
    size_t idx = shm_pages_.size();
    size_t file_off = idx * PAGE_SIZE;
    if (buf_ && file_off < size_) {
      size_t copy = size_ - file_off;
      if (copy > PAGE_SIZE) {
        copy = PAGE_SIZE;
      }
      memcpy(*page, buf_.get() + file_off, copy);
      if (copy < PAGE_SIZE) {
        memset(static_cast<uint8_t*>(*page) + copy, 0, PAGE_SIZE - copy);
      }
    }
    shm_pages_.push_back(*page);
  }
  /* Drop heap buffer once pages own the content. */
  buf_.reset();
  capacity_ = shm_pages_.size() * PAGE_SIZE;
  return kok();
}

void* Vnode::shm_page(size_t index) const {
  if (index >= shm_pages_.size()) {
    return nullptr;
  }
  return shm_pages_[index];
}

KStatus Vnode::resize(size_t new_size) {
  if (kind_ != VnodeKind::Reg) {
    return kerr(KError::Inval);
  }
  if (new_size > VFS_REG_MAX) {
    return kerr(KError::Nomem);
  }
  if (auto st = ensure_capacity(new_size == 0 ? 1 : new_size); !st) {
    return st;
  }
  if (!shm_pages_.empty()) {
    if (new_size > size_) {
      size_t off = size_;
      while (off < new_size) {
        size_t page_i = off / PAGE_SIZE;
        size_t page_off = off % PAGE_SIZE;
        void* page = shm_page(page_i);
        if (page == nullptr) {
          return kerr(KError::Nomem);
        }
        size_t n = PAGE_SIZE - page_off;
        if (n > new_size - off) {
          n = new_size - off;
        }
        memset(static_cast<uint8_t*>(page) + page_off, 0, n);
        off += n;
      }
    }
  } else if (buf_ && new_size > size_) {
    memset(buf_.get() + size_, 0, new_size - size_);
  }
  size_ = new_size;
  touch();
  return kok();
}

KResult<int64_t> Vnode::read_at(size_t offset, uintptr_t user_buf,
                                size_t len) const {
  if (kind_ != VnodeKind::Reg) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0) {
    return int64_t{0};
  }
  if (offset >= size_) {
    return int64_t{0};
  }
  size_t avail = size_ - offset;
  size_t n = len < avail ? len : avail;
  if (!shm_pages_.empty()) {
    size_t done = 0;
    while (done < n) {
      size_t page_i = (offset + done) / PAGE_SIZE;
      size_t page_off = (offset + done) % PAGE_SIZE;
      void* page = shm_page(page_i);
      if (page == nullptr) {
        return kerr_t<int64_t>(KError::Fault);
      }
      size_t chunk = PAGE_SIZE - page_off;
      if (chunk > n - done) {
        chunk = n - done;
      }
      if (!UAccess::copyout(user_buf + done,
                            static_cast<uint8_t*>(page) + page_off, chunk)) {
        return kerr_t<int64_t>(KError::Fault);
      }
      done += chunk;
    }
    return static_cast<int64_t>(n);
  }
  if (data() == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (!UAccess::copyout(user_buf, data() + offset, n)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return static_cast<int64_t>(n);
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
  if (!shm_pages_.empty()) {
    size_t done = 0;
    while (done < len) {
      size_t page_i = (offset + done) / PAGE_SIZE;
      size_t page_off = (offset + done) % PAGE_SIZE;
      void* page = shm_page(page_i);
      if (page == nullptr) {
        return kerr_t<int64_t>(KError::Fault);
      }
      size_t chunk = PAGE_SIZE - page_off;
      if (chunk > len - done) {
        chunk = len - done;
      }
      if (!UAccess::copyin(static_cast<uint8_t*>(page) + page_off,
                           user_buf + done, chunk)) {
        return kerr_t<int64_t>(KError::Fault);
      }
      done += chunk;
    }
    if (end > size_) {
      size_ = end;
    }
    touch();
    return static_cast<int64_t>(len);
  }
  if (!UAccess::copyin(buf_.get() + offset, user_buf, len)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  if (end > size_) {
    size_ = end;
  }
  touch();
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
  if (vnode->kind() == VnodeKind::Console) {
    return open_console(flags);
  }
  if (vnode->kind() == VnodeKind::Block) {
    return {}; /* raw block open not wired yet */
  }
  if (vnode->kind() == VnodeKind::Dir &&
      (flags & VFS_O_ACCMODE) != VFS_O_RDONLY) {
    return {}; /* directories are read-only handles */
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

KRefPtr<File> File::open_console(int flags) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  auto* dev = new (std::nothrow) ConsoleDevice(flags);
  if (dev == nullptr) {
    delete f;
    return {};
  }
  f->open_ = std::unique_ptr<Device>(dev);
  f->offset_ = 0;
  f->flags_ = flags;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

PipeDevice::PipeDevice(KRefPtr<Pipe> pipe, bool write_end)
    : pipe_(std::move(pipe)), write_end_(write_end) {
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
  if (write_end_) {
    pipe_->detach_writer();
  } else {
    pipe_->detach_reader();
  }
}

KResult<int64_t> PipeDevice::read(uintptr_t user_buf, size_t len) {
  if (write_end_ || !pipe_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return pipe_->read(user_buf, len);
}

KResult<int64_t> PipeDevice::write(uintptr_t user_buf, size_t len) {
  if (!write_end_ || !pipe_) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return pipe_->write(user_buf, len);
}

uint16_t PipeDevice::poll(uint16_t events) const {
  if (!pipe_) {
    return DAVEOS_POLLNVAL;
  }
  return pipe_->poll(write_end_, events);
}

void PipeDevice::poll_subscribe(PollWaiter* w) {
  if (pipe_ && w != nullptr) {
    pipe_->poll_subscribe(w);
  }
}

void PipeDevice::poll_unsubscribe(PollWaiter* w) {
  if (pipe_ && w != nullptr) {
    pipe_->poll_unsubscribe(w);
  }
}

uint32_t PipeDevice::mode() const { return VFS_S_IFIFO | 0600; }

Pipe* PipeDevice::as_pipe() { return pipe_.get(); }

bool PipeDevice::pipe_write_end() const { return write_end_; }

KRefPtr<File> File::open_pipe(const KRefPtr<Pipe>& pipe, bool write_end) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  auto* dev = new (std::nothrow) PipeDevice(pipe, write_end);
  if (dev == nullptr) {
    delete f;
    return {};
  }
  f->open_ = std::unique_ptr<Device>(dev);
  f->flags_ = write_end ? VFS_O_WRONLY : VFS_O_RDONLY;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_eventfd(std::unique_ptr<EventFd> efd) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::unique_ptr<Device>(std::move(efd));
  f->flags_ = VFS_O_RDWR;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_timerfd(std::unique_ptr<TimerFd> tfd) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::unique_ptr<Device>(std::move(tfd));
  f->flags_ = VFS_O_RDONLY;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_epoll(std::unique_ptr<Epoll> ep) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::unique_ptr<Device>(std::move(ep));
  f->flags_ = VFS_O_RDWR;
  f->ref_ = 1;
  return KRefPtr<File>::adopt(f);
}

KRefPtr<File> File::open_unix(std::unique_ptr<UnixSock> sock) {
  File* f = new (std::nothrow) File();
  if (f == nullptr) {
    return {};
  }
  f->open_ = std::unique_ptr<Device>(std::move(sock));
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

File::~File() = default;

Device* File::device() const {
  if (auto* p = std::get_if<std::unique_ptr<Device>>(&open_)) {
    return p->get();
  }
  return nullptr;
}

TimerFd* File::timerfd() const {
  return device() != nullptr ? device()->as_timerfd() : nullptr;
}

Epoll* File::epoll() const {
  return device() != nullptr ? device()->as_epoll() : nullptr;
}

Pipe* File::pipe() const {
  return device() != nullptr ? device()->as_pipe() : nullptr;
}

bool File::pipe_write_end() const {
  return device() != nullptr ? device()->pipe_write_end() : false;
}

Vnode* File::vnode() const {
  if (auto* vn = std::get_if<KRefPtr<Vnode>>(&open_)) {
    return vn->get();
  }
  return nullptr;
}

UnixSock* File::unix_sock() const {
  return device() != nullptr ? device()->as_unix() : nullptr;
}

KStatus File::fill_status(DaveWireStatus* out) const {
  if (Vnode* vn = vnode()) {
    if (vn->fs() != nullptr && vn->fs_id() != 0) {
      return vn->fs()->inode_status(vn->fs_id(), out);
    }
    vn->fill_status(out);
    return kok();
  }
  if (Device* dev = device()) {
    return dev->fill_status(out);
  }
  return kerr(KError::Inval);
}

uint16_t File::poll(uint16_t events) const {
  if (Device* dev = device()) {
    return dev->poll(events);
  }
  auto* vnode = std::get_if<KRefPtr<Vnode>>(&open_);
  if (vnode == nullptr || !*vnode) {
    return DAVEOS_POLLNVAL;
  }
  uint16_t rev = 0;
  int acc = flags_ & VFS_O_ACCMODE;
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
  if (Device* dev = device()) {
    dev->poll_subscribe(w);
  }
}

void File::poll_unsubscribe(PollWaiter* w) {
  if (Device* dev = device()) {
    dev->poll_unsubscribe(w);
  }
}

KResult<int64_t> File::read(uintptr_t user_buf, size_t len) {
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_WRONLY) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0) {
    return int64_t{0};
  }
  if (Device* dev = device()) {
    return dev->read(user_buf, len);
  }
  auto* vnode = std::get_if<KRefPtr<Vnode>>(&open_);
  if (vnode == nullptr || !*vnode) {
    return kerr_t<int64_t>(KError::Inval);
  }

  if ((*vnode)->kind() != VnodeKind::Reg) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if ((*vnode)->fs() != nullptr && (*vnode)->fs_id() != 0) {
    auto n = (*vnode)->fs()->read((*vnode)->fs_id(), offset_, user_buf,
                                       len);
    if (n) {
      offset_ += static_cast<size_t>(*n);
    }
    return n;
  }
  if ((*vnode)->data() == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  auto n = (*vnode)->read_at(offset_, user_buf, len);
  if (n) {
    offset_ += static_cast<size_t>(*n);
  }
  return n;
}

KResult<int64_t> File::write(uintptr_t user_buf, size_t len) {
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_RDONLY) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (len == 0) {
    return int64_t{0};
  }
  if (Device* dev = device()) {
    return dev->write(user_buf, len);
  }
  auto* vnode = std::get_if<KRefPtr<Vnode>>(&open_);
  if (vnode == nullptr || !*vnode) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if ((*vnode)->kind() != VnodeKind::Reg) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if ((*vnode)->fs() != nullptr && (*vnode)->fs_id() != 0) {
    auto n = (*vnode)->fs()->write((*vnode)->fs_id(), offset_,
                                        user_buf, len);
    if (n) {
      offset_ += static_cast<size_t>(*n);
    }
    return n;
  }
  auto n = (*vnode)->write_at(offset_, user_buf, len);
  if (n) {
    offset_ += static_cast<size_t>(*n);
  }
  return n;
}

KResult<int64_t> File::readdir(uintptr_t entry_uaddr) {
  auto* vnode = std::get_if<KRefPtr<Vnode>>(&open_);
  if (vnode == nullptr || !*vnode || (*vnode)->kind() != VnodeKind::Dir) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if (entry_uaddr == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  if ((*vnode)->fs() != nullptr && (*vnode)->fs_id() != 0) {
    /* Merge ramfs overlay children (socks) before davefs dirents. */
    while (offset_ < (*vnode)->child_count()) {
      auto child = (*vnode)->child_at(offset_);
      offset_++;
      if (!child) {
        continue;
      }
      DaveGuestDirEntry entry{};
      switch (child->kind()) {
        case VnodeKind::Dir:
          entry.type = VFS_DT_DIR;
          break;
        case VnodeKind::Reg:
          entry.type = VFS_DT_REG;
          break;
        case VnodeKind::Console:
          entry.type = VFS_DT_CHR;
          break;
        case VnodeKind::Block:
          entry.type = VFS_DT_BLK;
          break;
        case VnodeKind::Symlink:
          entry.type = VFS_DT_LNK;
          break;
        case VnodeKind::Sock:
          entry.type = VFS_DT_UNKNOWN;
          break;
        default:
          entry.type = VFS_DT_UNKNOWN;
          break;
      }
      std::string_view nm = (*vnode)->child_name_at(offset_ - 1);
      size_t n = nm.size();
      if (n >= VFS_GUEST_DIR_NAME_MAX) {
        n = VFS_GUEST_DIR_NAME_MAX - 1;
      }
      if (n > 0) {
        memcpy(entry.name, nm.data(), n);
      }
      entry.name[n] = '\0';
      if (!UAccess::copyout(entry_uaddr, &entry, sizeof(entry))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      return int64_t{1};
    }
    size_t dave_off = offset_ - (*vnode)->child_count();
    auto n = (*vnode)->fs()->readdir((*vnode)->fs_id(), &dave_off,
                                          entry_uaddr);
    if (n) {
      offset_ = (*vnode)->child_count() + dave_off;
    }
    return n;
  }
  while (offset_ < (*vnode)->child_count()) {
    auto child = (*vnode)->child_at(offset_);
    offset_++;
    if (!child) {
      continue;
    }
    DaveGuestDirEntry entry{};
    switch (child->kind()) {
      case VnodeKind::Dir:
        entry.type = VFS_DT_DIR;
        break;
      case VnodeKind::Reg:
        entry.type = VFS_DT_REG;
        break;
      case VnodeKind::Console:
        entry.type = VFS_DT_CHR;
        break;
      case VnodeKind::Block:
        entry.type = VFS_DT_BLK;
        break;
      case VnodeKind::Symlink:
        entry.type = VFS_DT_LNK;
        break;
      default:
        entry.type = VFS_DT_UNKNOWN;
        break;
    }
    std::string_view nm = (*vnode)->child_name_at(offset_ - 1);
    size_t n = nm.size();
    if (n >= VFS_GUEST_DIR_NAME_MAX) {
      n = VFS_GUEST_DIR_NAME_MAX - 1;
    }
    if (n > 0) {
      memcpy(entry.name, nm.data(), n);
    }
    entry.name[n] = '\0';
    if (!UAccess::copyout(entry_uaddr, &entry, sizeof(entry))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    return int64_t{1};
  }
  return int64_t{0};
}

KRefPtr<Vnode> Vfs::add(VnodeKind kind, std::string_view name, const void* data,
                        size_t size) {
  return Vnode::create(kind, name, data, size);
}

KStatus Vfs::link_child(Vnode* dir, std::string_view name,
                        KRefPtr<Vnode> child) {
  return dir->add_child(name, child);
}

Filesystem* Vfs::fs_of(const Vnode* vn) const {
  return vn != nullptr ? vn->fs() : nullptr;
}

FsNodeId Vfs::fs_dir_id(const Vnode* vn) const {
  if (vn != nullptr && vn->fs() != nullptr && vn->fs_id() != 0 &&
      vn->kind() == VnodeKind::Dir) {
    return vn->fs_id();
  }
  return 0;
}

const Vfs::Mount* Vfs::find_mount_root(const Vnode* vn) const {
  if (vn == nullptr) {
    return nullptr;
  }
  for (const auto& m : mounts_) {
    if (m.root_vn && m.root_vn.get() == vn) {
      return &m;
    }
  }
  return nullptr;
}

const Vfs::Mount* Vfs::find_cover_mount(Filesystem* fs, FsNodeId id) const {
  if (fs == nullptr || id == 0) {
    return nullptr;
  }
  for (const auto& m : mounts_) {
    if (m.cover_id != 0 && m.cover_fs == fs && m.cover_id == id) {
      return &m;
    }
  }
  return nullptr;
}

void Vfs::copy_cstr(char* dst, size_t dst_len, const char* src) {
  if (dst == nullptr || dst_len == 0) {
    return;
  }
  if (src == nullptr) {
    dst[0] = '\0';
    return;
  }
  size_t n = strlen(src);
  if (n >= dst_len) {
    n = dst_len - 1;
  }
  memcpy(dst, src, n);
  dst[n] = '\0';
}

KStatus Vfs::add_mount(Filesystem* fs, Filesystem* cover_fs, FsNodeId cover_id,
                       KRefPtr<Vnode> root_vn, bool owns_fs, const char* source,
                       const char* fstype) {
  /* |fs| may be null for vnode-backed tmpfs/ramfs mounts. */
  if (!root_vn || mounts_.size() >= mounts_.capacity()) {
    return kerr(KError::Nomem);
  }
  Mount m{};
  m.fs = fs;
  m.cover_fs = cover_fs;
  m.cover_id = cover_id;
  m.root_vn = std::move(root_vn);
  m.owns_fs = owns_fs;
  copy_cstr(m.source, sizeof(m.source), source != nullptr ? source : "");
  copy_cstr(m.fstype, sizeof(m.fstype), fstype != nullptr ? fstype : "");
  mounts_.push_back(std::move(m));
  return kok();
}

bool Vfs::cwd_under_mount(const Mount& m, Vnode* cwd) const {
  if (cwd == nullptr || !m.root_vn) {
    return false;
  }
  /* Mount-root cwd is always busy. Real volumes: any cwd on that FS. */
  if (cwd == m.root_vn.get()) {
    return true;
  }
  if (m.owns_fs && m.fs != nullptr && cwd->fs() == m.fs) {
    return true;
  }
  /* tmpfs: walk the vnode parent_ chain up to the mount root. */
  if (m.fs == nullptr) {
    for (Vnode* cur = cwd; cur != nullptr; cur = cur->parent()) {
      if (cur == m.root_vn.get()) {
        return true;
      }
    }
  }
  return false;
}

KStatus Vfs::sys_mount(std::string_view source, std::string_view target,
                       std::string_view fstype, unsigned long flags,
                       uintptr_t data, Vnode* cwd) {
  (void)data;
  if (source.empty() || target.empty()) {
    return kerr(KError::Inval);
  }

  auto tgt = lookup(target, cwd, true);
  if (!tgt || tgt->kind() != VnodeKind::Dir || tgt->fs() == nullptr ||
      tgt->fs_id() == 0) {
    return kerr(KError::Inval);
  }
  if (tgt.get() == root_.get()) {
    return kerr(KError::Inval); /* refuse covering / */
  }
  if (find_cover_mount(tgt->fs(), tgt->fs_id()) != nullptr ||
      find_mount_root(tgt.get()) != nullptr) {
    return kerr(KError::Exist);
  }

  const bool bind = (flags & DAVEOS_MS_BIND) != 0 || fstype == "bind";
  if (bind) {
    auto src = lookup(source, cwd, true);
    if (!src || src->kind() != VnodeKind::Dir || src->fs() == nullptr ||
        src->fs_id() == 0) {
      return kerr(KError::Inval);
    }
    if (src.get() == tgt.get() ||
        (src->fs() == tgt->fs() && src->fs_id() == tgt->fs_id())) {
      return kerr(KError::Inval);
    }
    auto bind_root = Vnode::create(VnodeKind::Dir, "", nullptr, 0);
    if (!bind_root) {
      return kerr(KError::Nomem);
    }
    bind_root->set_fs(src->fs(), src->fs_id());
    char src_path[VFS_NAME_MAX];
    if (!format_path(src.get(), src_path, sizeof(src_path))) {
      copy_cstr(src_path, sizeof(src_path), source.data());
    }
    return add_mount(src->fs(), tgt->fs(), tgt->fs_id(), std::move(bind_root),
                     false, src_path, "bind");
  }

  /* In-memory ramfs (Linux tmpfs/ramfs); |source| is a label only. */
  if (fstype == "tmpfs" || fstype == "ramfs") {
    auto tmp_root = Vnode::create(VnodeKind::Dir, "", nullptr, 0);
    if (!tmp_root) {
      return kerr(KError::Nomem);
    }
    char src_label[64];
    copy_cstr(src_label, sizeof(src_label),
              source.empty() ? "none" : source.data());
    return add_mount(nullptr, tgt->fs(), tgt->fs_id(), std::move(tmp_root),
                     true, src_label, fstype == "ramfs" ? "ramfs" : "tmpfs");
  }

  /* Type: omit / empty / "auto" => probe; "davefs" => same path; else fail. */
  bool type_ok = fstype.empty() || fstype == "auto" || fstype == "davefs";
  if (!type_ok) {
    return kerr(KError::Inval);
  }

  auto src = lookup(source, cwd, true);
  if (!src || src->kind() != VnodeKind::Block || src->fs() == nullptr ||
      src->fs_id() == 0) {
    return kerr(KError::Inval);
  }
  uint32_t rdev = 0;
  if (src->fs() == static_cast<Filesystem*>(&davefs)) {
    rdev = davefs.inode_rdev(src->fs_id());
  } else if (src->fs() == static_cast<Filesystem*>(&davefs_ram)) {
    rdev = davefs_ram.inode_rdev(src->fs_id());
  } else {
    return kerr(KError::Inval);
  }
  if (rdev != VFS_RDEV_RAMDISK || g_ram_dev == nullptr) {
    return kerr(KError::Inval);
  }
  if (davefs_ram.mounted()) {
    return kerr(KError::Exist);
  }

  if (!davefs_ram.mount(*g_ram_dev)) {
    if (!davefs_ram.format(*g_ram_dev)) {
      davefs_ram.unmount();
      return kerr(KError::Inval);
    }
  }

  auto ram_root = Vnode::create(VnodeKind::Dir, "", nullptr, 0);
  if (!ram_root) {
    davefs_ram.unmount();
    return kerr(KError::Nomem);
  }
  ram_root->set_fs(&davefs_ram, davefs_ram.root_id());
  if (auto st = add_mount(&davefs_ram, tgt->fs(), tgt->fs_id(),
                          std::move(ram_root), true, "/dev/ramdisk", "davefs");
      !st) {
    davefs_ram.unmount();
    return st;
  }
  return kok();
}

KResult<int> Vfs::getmounts(uintptr_t buf_uaddr, int max) const {
  if (buf_uaddr == 0 || max <= 0) {
    return kerr_t<int>(KError::Inval);
  }
  constexpr int k_max = 8;
  if (max > k_max) {
    max = k_max;
  }
  DaveOsMountInfo local[k_max]{};
  int n = 0;
  for (size_t i = 0; i < mounts_.size() && n < max; i++) {
    const Mount& m = mounts_[i];
    copy_cstr(local[n].source, sizeof(local[n].source), m.source);
    copy_cstr(local[n].fstype, sizeof(local[n].fstype), m.fstype);
    if (m.cover_id == 0 || m.cover_fs == nullptr) {
      copy_cstr(local[n].target, sizeof(local[n].target), "/");
    } else if (!format_fs_path(m.cover_fs, m.cover_id, local[n].target,
                               sizeof(local[n].target))) {
      copy_cstr(local[n].target, sizeof(local[n].target), "?");
    }
    n++;
  }
  if (n > 0 && !UAccess::copyout(buf_uaddr, local,
                                 static_cast<size_t>(n) * sizeof(local[0]))) {
    return kerr_t<int>(KError::Fault);
  }
  return n;
}

KStatus Vfs::sys_umount(std::string_view target, int flags, Vnode* cwd) {
  (void)flags;
  (void)cwd;
  if (target.empty()) {
    return kerr(KError::Inval);
  }
  auto tgt = lookup(target, cwd, true);
  if (!tgt) {
    return kerr(KError::NotFound);
  }
  /* Prefer mount-point match (cover), then mount-root vnode. */
  size_t idx = mounts_.size();
  if (tgt->fs() != nullptr && tgt->fs_id() != 0) {
    for (size_t i = 0; i < mounts_.size(); i++) {
      if (mounts_[i].cover_id != 0 && mounts_[i].cover_fs == tgt->fs() &&
          mounts_[i].cover_id == tgt->fs_id()) {
        idx = i;
        break;
      }
    }
  }
  if (idx >= mounts_.size()) {
    for (size_t i = 0; i < mounts_.size(); i++) {
      if (mounts_[i].root_vn && mounts_[i].root_vn.get() == tgt.get()) {
        idx = i;
        break;
      }
    }
  }
  if (idx >= mounts_.size()) {
    return kerr(KError::Inval);
  }
  if (mounts_[idx].cover_id == 0) {
    return kerr(KError::Inval); /* cannot umount / */
  }

  Vnode* cur =
      Process::current != nullptr ? Process::current->fds.cwd() : nullptr;
  if (cwd_under_mount(mounts_[idx], cur)) {
    return kerr(KError::Again);
  }

  const bool owns = mounts_[idx].owns_fs;
  Filesystem* fs = mounts_[idx].fs;
  mounts_.erase(mounts_.begin() + static_cast<std::ptrdiff_t>(idx));
  if (owns && fs == static_cast<Filesystem*>(&davefs_ram)) {
    davefs_ram.unmount();
  }
  return kok();
}

KRefPtr<Vnode> Vfs::pin_fs_dir(Filesystem* fs, FsNodeId id) const {
  if (fs == nullptr || id == 0) {
    return {};
  }
  for (const auto& m : mounts_) {
    if (m.root_vn && m.root_vn->fs() == fs && m.root_vn->fs_id() == id) {
      return m.root_vn;
    }
  }
  if (tmp_ && tmp_->fs() == fs && tmp_->fs_id() == id) {
    return tmp_;
  }
  for (const auto& p : fs_pins_) {
    if (p && p->fs() == fs && p->fs_id() == id) {
      return p;
    }
  }
  auto vn = Vnode::create(VnodeKind::Dir, "", nullptr, 0);
  if (!vn) {
    return {};
  }
  vn->set_fs(fs, id);
  fs_pins_.push_back(vn);
  return vn;
}

KRefPtr<Vnode> Vfs::vnode_from_fs(Filesystem* fs, FsNodeId id) const {
  if (fs == nullptr || id == 0) {
    return {};
  }
  if (const Mount* cover = find_cover_mount(fs, id)) {
    return cover->root_vn;
  }
  for (const auto& m : mounts_) {
    if (m.root_vn && m.root_vn->fs() == fs && m.root_vn->fs_id() == id) {
      return m.root_vn;
    }
  }
  if (tmp_ && tmp_->fs() == fs && tmp_->fs_id() == id) {
    return tmp_;
  }
  uint32_t mode = fs->inode_mode(id);
  if (mode == 0) {
    return {};
  }
  uint32_t type = mode & VFS_S_IFMT;
  if (type == VFS_S_IFDIR) {
    return pin_fs_dir(fs, id);
  }
  VnodeKind kind = VnodeKind::Reg;
  if (type == VFS_S_IFCHR) {
    kind = VnodeKind::Console;
  } else if (type == VFS_S_IFBLK) {
    kind = VnodeKind::Block;
  } else if (type == VFS_S_IFLNK) {
    kind = VnodeKind::Symlink;
  }
  KRefPtr<Vnode> vn;
  if (kind == VnodeKind::Symlink) {
    DaveWireStatus st{};
    if (!fs->inode_status(id, &st)) {
      return {};
    }
    char tgt[VFS_NAME_MAX];
    size_t len = static_cast<size_t>(st.size);
    if (len >= sizeof(tgt)) {
      len = sizeof(tgt) - 1;
    }
    if (len > 0) {
      if (!fs->read_kernel(id, 0, tgt, len)) {
        return {};
      }
    }
    tgt[len] = '\0';
    vn = Vnode::create(kind, "", tgt, len);
  } else {
    vn = Vnode::create(kind, "", nullptr, 0);
  }
  if (!vn) {
    return {};
  }
  vn->set_fs(fs, id);
  vn->set_permissions(mode);
  return vn;
}

KStatus Vfs::ensure_dir(Filesystem& fs, FsNodeId parent, const char* name,
                        FsNodeId* out_id) {
  auto existing = fs.lookup_at(parent, name);
  if (existing) {
    if (out_id != nullptr) {
      *out_id = *existing;
    }
    return kok();
  }
  if (auto st = fs.mkdir_at(parent, name); !st) {
    return st;
  }
  auto created = fs.lookup_at(parent, name);
  if (!created) {
    return kerr(created.error());
  }
  if (out_id != nullptr) {
    *out_id = *created;
  }
  return kok();
}

KStatus Vfs::ensure_special(Filesystem& fs, FsNodeId parent, const char* name,
                            uint32_t mode, uint32_t rdev) {
  auto existing = fs.lookup_at(parent, name);
  if (existing) {
    return kok();
  }
  auto id = fs.create_special_at(parent, name, mode, rdev);
  if (!id) {
    return kerr(id.error());
  }
  return kok();
}

void Vfs::seed_bin(Filesystem& fs) {
  FsNodeId bin_id = 0;
  FsNodeId root = fs.root_id();
  if (!ensure_dir(fs, root, "bin", &bin_id)) {
    return;
  }
  size_t n = UserImages::count();
  for (size_t i = 0; i < n; i++) {
    const UserImage* img = UserImages::at(i);
    if (img == nullptr || img->name == nullptr || img->data == nullptr ||
        img->len == 0) {
      continue;
    }
    if (strlen(img->name) >= DAVEFS_NAME_MAX) {
      continue;
    }
    auto existing = fs.lookup_at(bin_id, img->name);
    if (existing) {
      continue;
    }
    auto id = fs.create_file_at(bin_id, img->name);
    if (!id) {
      continue;
    }
    (void)fs.set_mode(*id, 0755);
    (void)fs.write_kernel(*id, 0, img->data, img->len);
  }
  /* Small demo payload for user/fs.S (open "msg" from /). */
  auto msg = fs.lookup_at(root, "msg");
  if (!msg) {
    auto id = fs.create_file_at(root, "msg");
    if (id) {
      (void)fs.write_kernel(*id, 0, k_msg, sizeof(k_msg) - 1u);
    }
  }
}

void Vfs::init() {
  block_fs_init();
  root_ = add(VnodeKind::Dir, "", nullptr, 0);
  if (!root_) {
    return;
  }
  if (!davefs.mounted()) {
    /* No block device: empty ramfs root (should not happen with RamDisk). */
    return;
  }
  root_->set_fs(&davefs, davefs.root_id());
  (void)add_mount(&davefs, nullptr, 0, root_, true,
                  g_ramdisk_is_root ? "ramdisk" : "virtio-blk", "davefs");

  FsNodeId dev_id = 0;
  FsNodeId tmp_id = 0;
  FsNodeId root_id = davefs.root_id();
  (void)ensure_dir(davefs, root_id, "dev", &dev_id);
  (void)ensure_dir(davefs, root_id, "bin", nullptr);
  (void)ensure_dir(davefs, root_id, "lib", nullptr);
  (void)ensure_dir(davefs, root_id, "tmp", &tmp_id);
  if (tmp_id != 0) {
    tmp_ = pin_fs_dir(&davefs, tmp_id);
  }

  if (dev_id != 0) {
    (void)ensure_special(davefs, dev_id, "console", VFS_S_IFCHR | 0666,
                         VFS_RDEV_CONSOLE);
    /* Linux-style POSIX shm: tmpfs at /dev/shm. */
    FsNodeId shm_cover = 0;
    if (ensure_dir(davefs, dev_id, "shm", &shm_cover)) {
      auto shm_root = Vnode::create(VnodeKind::Dir, "", nullptr, 0);
      if (shm_root) {
        (void)add_mount(nullptr, &davefs, shm_cover, std::move(shm_root), true,
                        "tmpfs", "tmpfs");
      }
    }
  }

  /* Empty /ramdisk mount point + /dev/ramdisk when a spare RamDisk exists. */
  if (!g_ramdisk_is_root && g_ram_dev) {
    (void)ensure_dir(davefs, root_id, "ramdisk", nullptr);
    if (dev_id != 0) {
      (void)ensure_special(davefs, dev_id, "ramdisk", VFS_S_IFBLK | 0666,
                           VFS_RDEV_RAMDISK);
    }
  }

  seed_bin(davefs);
  console_ = lookup("/dev/console");
}

KRefPtr<Vnode> Vfs::lookup(std::string_view path, Vnode* cwd,
                           bool follow) const {
  return lookup_ex(path, cwd, follow, 0);
}

KRefPtr<Vnode> Vfs::lookup_ex(std::string_view path, Vnode* cwd,
                              bool follow_last, unsigned depth) const {
  if (!root_) {
    return {};
  }
  KRefPtr<Vnode> cur;
  if (!path.empty() && path.front() == '/') {
    cur = root_;
  } else if (cwd != nullptr && cwd->kind() == VnodeKind::Dir) {
    cur = KRefPtr<Vnode>::share(cwd);
  } else if (cwd != nullptr && cwd->kind() == VnodeKind::Symlink) {
    /* Relative symlink resolution uses the link's parent as base. */
    Vnode* p = cwd->parent();
    cur = p != nullptr ? KRefPtr<Vnode>::share(p) : root_;
  } else {
    cur = root_;
  }
  std::string_view rest = path_skip_slashes(path);
  if (rest.empty()) {
    return cur;
  }
  while (!rest.empty()) {
    std::string_view comp = path_next_component(&rest);
    if (comp.empty() || comp == ".") {
      continue;
    }
    if (comp == "..") {
      if (const Mount* m = find_mount_root(cur.get())) {
        /* Ascend out of a non-root mount onto the cover's parent FS. */
        if (m->cover_id != 0 && m->cover_fs != nullptr) {
          auto parent = m->cover_fs->lookup_at(m->cover_id, "..");
          if (!parent) {
            return {};
          }
          auto vn = vnode_from_fs(m->cover_fs, *parent);
          if (!vn) {
            return {};
          }
          cur = std::move(vn);
          continue;
        }
        /* Already at VFS root mount. */
        cur = root_;
        continue;
      }
      if (Filesystem* fs = cur->fs(); fs != nullptr && cur->fs_id() != 0) {
        auto parent = fs->lookup_at(cur->fs_id(), "..");
        if (!parent) {
          return {};
        }
        if (*parent == fs->root_id()) {
          cur = vnode_from_fs(fs, *parent);
          if (!cur) {
            cur = root_;
          }
        } else {
          auto vn = vnode_from_fs(fs, *parent);
          if (!vn) {
            return {};
          }
          cur = std::move(vn);
        }
        continue;
      }
      if (Vnode* p = cur->parent(); p != nullptr) {
        cur = KRefPtr<Vnode>::share(p);
      }
      continue;
    }
    if (cur->kind() != VnodeKind::Dir) {
      return {};
    }
    /* Ramfs overlay children (AF_UNIX socks, etc.) win over davefs. */
    if (auto overlay = cur->lookup_child(comp)) {
      std::string_view more = path_skip_slashes(rest);
      const bool follow_this = !more.empty() || follow_last;
      if (overlay->kind() == VnodeKind::Symlink && follow_this) {
        if (depth >= VFS_SYMLINK_MAX) {
          return {};
        }
        std::string_view tgt = overlay->target();
        if (tgt.empty()) {
          return {};
        }
        auto resolved = lookup_ex(tgt, overlay.get(), true, depth + 1);
        if (!resolved) {
          return {};
        }
        cur = std::move(resolved);
      } else {
        cur = std::move(overlay);
      }
      continue;
    }
    /* Component walk through the mounted Filesystem. */
    if (Filesystem* fs = cur->fs(); fs != nullptr && cur->fs_id() != 0) {
      if (comp.size() >= DAVEFS_NAME_MAX) {
        return {};
      }
      auto id = fs->lookup_at(cur->fs_id(), comp);
      if (!id) {
        return {};
      }
      auto next = vnode_from_fs(fs, *id);
      if (!next) {
        return {};
      }
      std::string_view more = path_skip_slashes(rest);
      const bool follow_this = !more.empty() || follow_last;
      if (next->kind() == VnodeKind::Symlink && follow_this) {
        if (depth >= VFS_SYMLINK_MAX) {
          return {};
        }
        std::string_view tgt = next->target();
        if (tgt.empty()) {
          return {};
        }
        auto resolved = lookup_ex(tgt, next.get(), true, depth + 1);
        if (!resolved) {
          return {};
        }
        cur = std::move(resolved);
      } else {
        cur = std::move(next);
      }
      continue;
    }
    auto next = cur->lookup_child(comp);
    if (!next) {
      return {};
    }
    std::string_view more = path_skip_slashes(rest);
    const bool follow_this = !more.empty() || follow_last;
    if (next->kind() == VnodeKind::Symlink && follow_this) {
      if (depth >= VFS_SYMLINK_MAX) {
        return {};
      }
      std::string_view tgt = next->target();
      if (tgt.empty()) {
        return {};
      }
      auto resolved = lookup_ex(tgt, next.get(), true, depth + 1);
      if (!resolved) {
        return {};
      }
      next = std::move(resolved);
    }
    cur = std::move(next);
  }
  return cur;
}

KStatus Vfs::walk_parent(std::string_view path, Vnode* cwd, Vnode** parent_out,
                         std::string_view* name_out) const {
  if (!root_ || parent_out == nullptr || name_out == nullptr) {
    return kerr(KError::Inval);
  }
  bool absolute = !path.empty() && path.front() == '/';
  std::string_view rest = path_skip_slashes(path);
  if (rest.empty()) {
    return kerr(KError::Inval); /* cannot create/unlink the root */
  }
  size_t last_slash = std::string_view::npos;
  for (size_t i = 0; i < rest.size(); i++) {
    if (rest[i] == '/') {
      last_slash = i;
    }
  }
  std::string_view parent_path;
  std::string_view name;
  if (last_slash == std::string_view::npos) {
    parent_path = {};
    name = rest;
  } else {
    parent_path = rest.substr(0, last_slash);
    name = rest.substr(last_slash + 1);
  }
  name = path_skip_slashes(name);
  if (name.empty() || name == "." || name == ".." ||
      name.size() > VFS_COMP_MAX) {
    return kerr(KError::Inval);
  }
  KRefPtr<Vnode> parent;
  if (parent_path.empty() && !absolute) {
    parent = cwd != nullptr ? KRefPtr<Vnode>::share(cwd) : root_;
  } else if (parent_path.empty()) {
    parent = root_;
  } else if (absolute) {
    parent = lookup(parent_path, nullptr);
  } else {
    parent = lookup(parent_path, cwd);
  }
  if (!parent) {
    return kerr(KError::NotFound);
  }
  if (parent->kind() != VnodeKind::Dir) {
    return kerr(KError::Inval);
  }
  *parent_out = parent.get();
  *name_out = name;
  return kok();
}

KResult<KRefPtr<Vnode>> Vfs::create_file(std::string_view path, Vnode* cwd) {
  Vnode* parent = nullptr;
  std::string_view name;
  if (auto st = walk_parent(path, cwd, &parent, &name); !st) {
    return kerr_t<KRefPtr<Vnode>>(st.error());
  }
  if (Filesystem* fs = fs_of(parent); fs != nullptr) {
    if (uint32_t dir = fs_dir_id(parent); dir != 0) {
      auto ino = fs->create_file_at(dir, name);
      if (!ino) {
        return kerr_t<KRefPtr<Vnode>>(ino.error());
      }
      auto vn = vnode_from_fs(fs, *ino);
      if (!vn) {
        return kerr_t<KRefPtr<Vnode>>(KError::Nomem);
      }
      return vn;
    }
  }
  if (parent->lookup_child(name)) {
    return kerr_t<KRefPtr<Vnode>>(KError::Exist);
  }
  auto vn = add(VnodeKind::Reg, name, nullptr, 0);
  if (!vn) {
    return kerr_t<KRefPtr<Vnode>>(KError::Nomem);
  }
  if (auto st = link_child(parent, name, vn); !st) {
    return kerr_t<KRefPtr<Vnode>>(st.error());
  }
  return vn;
}

KStatus Vfs::mkdir(std::string_view path, Vnode* cwd) {
  Vnode* parent = nullptr;
  std::string_view name;
  if (auto st = walk_parent(path, cwd, &parent, &name); !st) {
    return st;
  }
  if (Filesystem* fs = fs_of(parent); fs != nullptr) {
    if (uint32_t dir = fs_dir_id(parent); dir != 0) {
      return fs->mkdir_at(dir, name);
    }
  }
  if (parent->lookup_child(name)) {
    return kerr(KError::Exist);
  }
  auto vn = add(VnodeKind::Dir, name, nullptr, 0);
  if (!vn) {
    return kerr(KError::Nomem);
  }
  return link_child(parent, name, vn);
}

KStatus Vfs::symlink(std::string_view target, std::string_view link,
                     Vnode* cwd) {
  if (target.empty() || target.size() > VFS_NAME_MAX) {
    return kerr(KError::Inval);
  }
  Vnode* parent = nullptr;
  std::string_view name;
  if (auto st = walk_parent(link, cwd, &parent, &name); !st) {
    return st;
  }
  if (Filesystem* fs = fs_of(parent); fs != nullptr) {
    if (uint32_t dir = fs_dir_id(parent); dir != 0) {
      auto ino = fs->create_symlink_at(dir, name, target);
      if (!ino) {
        return kerr(ino.error());
      }
      return kok();
    }
  }
  if (parent->lookup_child(name)) {
    return kerr(KError::Exist);
  }
  auto vn = add(VnodeKind::Symlink, name, target.data(), target.size());
  if (!vn) {
    return kerr(KError::Nomem);
  }
  return link_child(parent, name, vn);
}

KStatus Vfs::hardlink(std::string_view target, std::string_view link,
                      Vnode* cwd) {
  auto src = lookup(target, cwd, true);
  if (!src) {
    return kerr(KError::NotFound);
  }
  if (src->kind() != VnodeKind::Reg) {
    return kerr(KError::Inval); /* no directory hard links */
  }
  Vnode* parent = nullptr;
  std::string_view name;
  if (auto st = walk_parent(link, cwd, &parent, &name); !st) {
    return st;
  }
  if (Filesystem* fs = fs_of(parent); fs != nullptr && src->fs() == fs &&
      src->fs_id() != 0) {
    if (uint32_t dir = fs_dir_id(parent); dir != 0) {
      return fs->hardlink_at(dir, name, src->fs_id());
    }
  }
  if (parent->lookup_child(name)) {
    return kerr(KError::Exist);
  }
  return link_child(parent, name, src);
}

KResult<int64_t> Vfs::readlink(std::string_view path, uintptr_t buf_uaddr,
                               size_t buflen, Vnode* cwd) const {
  if (buf_uaddr == 0 || buflen == 0) {
    return kerr_t<int64_t>(KError::Inval);
  }
  auto vn = lookup(path, cwd, false);
  if (!vn) {
    return kerr_t<int64_t>(KError::NotFound);
  }
  if (vn->kind() != VnodeKind::Symlink) {
    return kerr_t<int64_t>(KError::Inval);
  }
  std::string_view tgt = vn->target();
  if (tgt.size() >= buflen) {
    return kerr_t<int64_t>(KError::Nomem); /* ENAMETOOLONG-ish */
  }
  if (tgt.size() > 0 &&
      !UAccess::copyout(buf_uaddr, tgt.data(), tgt.size())) {
    return kerr_t<int64_t>(KError::Fault);
  }
  char nul = '\0';
  if (!UAccess::copyout(buf_uaddr + tgt.size(), &nul, 1)) {
    return kerr_t<int64_t>(KError::Fault);
  }
  return static_cast<int64_t>(tgt.size());
}

KStatus Vfs::unlink(std::string_view path, Vnode* cwd) {
  Vnode* parent = nullptr;
  std::string_view name;
  if (auto st = walk_parent(path, cwd, &parent, &name); !st) {
    return st;
  }
  if (Filesystem* fs = fs_of(parent); fs != nullptr) {
    if (uint32_t dir = fs_dir_id(parent); dir != 0) {
      /* Prefer overlay unlink for AF_UNIX socks living on pinned dirs. */
      if (auto child = parent->lookup_child(name)) {
        if (child->kind() == VnodeKind::Sock) {
          return parent->remove_child(name);
        }
      }
      return fs->unlink_at(dir, name);
    }
  }
  auto child = parent->lookup_child(name);
  if (!child) {
    return kerr(KError::NotFound);
  }
  if (child->kind() == VnodeKind::Dir && !child->dir_empty()) {
    return kerr(KError::Inval); /* not empty */
  }
  if (child->kind() == VnodeKind::Console || child->kind() == VnodeKind::Block) {
    return kerr(KError::Inval);
  }
  if (find_mount_root(child.get()) != nullptr) {
    return kerr(KError::Inval);
  }
  return parent->remove_child(name);
}

KStatus Vfs::rename(std::string_view from, std::string_view to, Vnode* cwd) {
  Vnode* from_parent = nullptr;
  std::string_view from_name;
  if (auto st = walk_parent(from, cwd, &from_parent, &from_name); !st) {
    return st;
  }
  Vnode* to_parent = nullptr;
  std::string_view to_name;
  if (auto st = walk_parent(to, cwd, &to_parent, &to_name); !st) {
    return st;
  }
  if (from_parent == to_parent && from_name == to_name) {
    return kok();
  }

  Filesystem* from_fs = fs_of(from_parent);
  Filesystem* to_fs = fs_of(to_parent);
  if (from_fs != nullptr && from_fs == to_fs) {
    uint32_t from_dir = fs_dir_id(from_parent);
    uint32_t to_dir = fs_dir_id(to_parent);
    if (from_dir == 0 || to_dir == 0) {
      return kerr(KError::Inval);
    }
    auto src_ino = from_fs->lookup_at(from_dir, from_name);
    if (!src_ino) {
      return kerr(src_ino.error());
    }
    uint32_t mode = from_fs->inode_mode(*src_ino);
    if ((mode & VFS_S_IFMT) == VFS_S_IFDIR) {
      return kerr(KError::Inval); /* no davefs directory rename yet */
    }
    if ((mode & VFS_S_IFMT) == VFS_S_IFCHR ||
        (mode & VFS_S_IFMT) == VFS_S_IFBLK) {
      return kerr(KError::Inval);
    }
    auto existing = from_fs->lookup_at(to_dir, to_name);
    if (existing) {
      if (*existing == *src_ino) {
        return kok();
      }
      if (auto st = from_fs->unlink_at(to_dir, to_name); !st) {
        return st;
      }
    }
    if (auto st = from_fs->hardlink_at(to_dir, to_name, *src_ino); !st) {
      return st;
    }
    return from_fs->unlink_at(from_dir, from_name);
  }

  auto src = from_parent->lookup_child(from_name);
  if (!src) {
    return kerr(KError::NotFound);
  }
  if (src->kind() == VnodeKind::Console || src->kind() == VnodeKind::Block) {
    return kerr(KError::Inval);
  }

  /* Refuse to move a directory into itself or a descendant. */
  if (src->kind() == VnodeKind::Dir) {
    for (Vnode* p = to_parent; p != nullptr; p = p->parent()) {
      if (p == src.get()) {
        return kerr(KError::Inval);
      }
    }
  }

  auto dst = to_parent->lookup_child(to_name);
  if (dst) {
    if (dst.get() == src.get()) {
      return kok();
    }
    if (dst->kind() != src->kind()) {
      return kerr(KError::Exist);
    }
    if (dst->kind() == VnodeKind::Dir && !dst->dir_empty()) {
      return kerr(KError::Inval);
    }
    if (auto st = to_parent->remove_child(to_name); !st) {
      return st;
    }
  }

  if (auto st = from_parent->remove_child(from_name); !st) {
    return st;
  }
  return to_parent->add_child(to_name, std::move(src));
}

KStatus Vfs::status(std::string_view path, bool follow, DaveWireStatus* out,
                    Vnode* cwd) const {
  auto vn = lookup(path, cwd, follow);
  if (!vn) {
    return kerr(KError::NotFound);
  }
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    return vn->fs()->inode_status(vn->fs_id(), out);
  }
  vn->fill_status(out);
  return kok();
}

KStatus Vfs::set_permissions(std::string_view path, uint32_t mode, bool follow,
                             Vnode* cwd) {
  auto vn = lookup(path, cwd, follow);
  if (!vn) {
    return kerr(KError::NotFound);
  }
  if (vn->kind() == VnodeKind::Console || vn->kind() == VnodeKind::Block) {
    return kerr(KError::Inval);
  }
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    if (auto st = vn->fs()->set_mode(vn->fs_id(), mode); !st) {
      return st;
    }
  }
  vn->set_permissions(mode);
  return kok();
}

KStatus Vfs::set_mtime_ns(std::string_view path, int64_t ns, Vnode* cwd) {
  auto vn = lookup(path, cwd, true);
  if (!vn) {
    return kerr(KError::NotFound);
  }
  if (vn->kind() == VnodeKind::Console || vn->kind() == VnodeKind::Block) {
    return kerr(KError::Inval);
  }
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    if (auto st = vn->fs()->set_mtime(
            vn->fs_id(), static_cast<uint32_t>(ns)); !st) {
      return st;
    }
  }
  vn->set_mtime_ns(ns);
  return kok();
}

KStatus Vfs::format_fs_path(Filesystem* fs, FsNodeId id, char* buf,
                            size_t buflen) const {
  if (fs == nullptr || buf == nullptr || buflen == 0) {
    return kerr(KError::Inval);
  }
  constexpr size_t k_name_max = 64;
  char names[8][k_name_max];
  size_t depths = 0;
  FsNodeId cur = id;
  FsNodeId root = fs->root_id();
  while (cur != root && depths < 8) {
    auto parent = fs->lookup_at(cur, "..");
    if (!parent) {
      return kerr(parent.error());
    }
    auto n = fs->child_name(*parent, cur, names[depths], k_name_max);
    if (!n) {
      return kerr(n.error());
    }
    depths++;
    cur = *parent;
  }

  /* Mount prefix: path of the covered directory (empty for the root mount). */
  size_t pos = 0;
  const Mount* mount = nullptr;
  for (const auto& m : mounts_) {
    if (m.fs == fs) {
      mount = &m;
      break;
    }
  }
  if (mount != nullptr && mount->cover_id != 0 && mount->cover_fs != nullptr) {
    if (auto st = format_fs_path(mount->cover_fs, mount->cover_id, buf, buflen);
        !st) {
      return st;
    }
    pos = strlen(buf);
  }

  for (size_t i = depths; i > 0; i--) {
    size_t len = 0;
    while (len < k_name_max && names[i - 1][len] != '\0') {
      len++;
    }
    if (pos + 1 + len + 1 > buflen) {
      return kerr(KError::Nomem);
    }
    buf[pos++] = '/';
    memcpy(buf + pos, names[i - 1], len);
    pos += len;
  }
  if (pos == 0) {
    if (buflen < 2) {
      return kerr(KError::Nomem);
    }
    buf[0] = '/';
    buf[1] = '\0';
    return kok();
  }
  buf[pos] = '\0';
  return kok();
}

KStatus Vfs::format_vnode_path(Vnode* dir, char* buf, size_t buflen) const {
  /* Keep this helper separate so format_path's davefs path does not allocate
   * a large stack frame on the kernel stack. */
  constexpr size_t k_max_depth = 16;
  constexpr size_t k_name_max = 64;
  char names[k_max_depth][k_name_max];
  size_t depths = 0;
  Vnode* cur = dir;
  const Mount* mount = nullptr;
  while (cur != nullptr && depths < k_max_depth) {
    if (const Mount* m = find_mount_root(cur)) {
      mount = m;
      break;
    }
    if (cur->parent() == nullptr) {
      break;
    }
    std::string_view nm = cur->name();
    size_t n = nm.size();
    if (n >= k_name_max) {
      n = k_name_max - 1;
    }
    if (n > 0) {
      memcpy(names[depths], nm.data(), n);
    }
    names[depths][n] = '\0';
    depths++;
    cur = cur->parent();
  }

  size_t pos = 0;
  if (mount != nullptr && mount->cover_id != 0 && mount->cover_fs != nullptr) {
    if (auto st =
            format_fs_path(mount->cover_fs, mount->cover_id, buf, buflen);
        !st) {
      return st;
    }
    pos = strlen(buf);
  } else if (depths == 0) {
    if (buflen < 2) {
      return kerr(KError::Nomem);
    }
    buf[0] = '/';
    buf[1] = '\0';
    return kok();
  }

  for (size_t i = depths; i > 0; i--) {
    size_t len = strlen(names[i - 1]);
    if (pos + 1 + len + 1 > buflen) {
      return kerr(KError::Nomem);
    }
    buf[pos++] = '/';
    memcpy(buf + pos, names[i - 1], len);
    pos += len;
  }
  buf[pos] = '\0';
  return kok();
}

KStatus Vfs::format_path(Vnode* dir, char* buf, size_t buflen) const {
  if (dir == nullptr || buf == nullptr || buflen == 0) {
    return kerr(KError::Inval);
  }
  if (dir == root_.get()) {
    if (buflen < 2) {
      return kerr(KError::Nomem);
    }
    buf[0] = '/';
    buf[1] = '\0';
    return kok();
  }
  if (dir->fs() != nullptr && dir->fs_id() != 0) {
    return format_fs_path(dir->fs(), dir->fs_id(), buf, buflen);
  }
  return format_vnode_path(dir, buf, buflen);
}

Vfs vfs;

void FdTable::clear() {
  fds_.clear();
  cwd_.reset();
}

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

void FdTable::set_cwd(KRefPtr<Vnode> dir) { cwd_ = std::move(dir); }

KStatus FdTable::init_stdio() {
  clear();
  cwd_ = vfs.root();
  if (!cwd_) {
    return kerr(KError::NotFound);
  }
  fds_.assign(3, KRefPtr<File>{});
  for (int fd = 0; fd < 3; fd++) {
    int flags = (fd == 0) ? VFS_O_RDONLY : VFS_O_WRONLY;
    auto f = File::open_console(flags);
    if (!f) {
      clear();
      cwd_.reset();
      return kerr(KError::Nomem);
    }
    fds_[static_cast<size_t>(fd)] = std::move(f);
  }
  return kok();
}

KStatus FdTable::clone_from(const FdTable& src) {
  clear();
  cwd_ = src.cwd_;
  fds_.resize(src.fds_.size());
  for (size_t i = 0; i < src.fds_.size(); i++) {
    if (src.fds_[i]) {
      fds_[i] = src.fds_[i]; /* copy bumps File ref */
    }
  }
  return kok();
}

KResult<int> FdTable::open(std::string_view path, int flags) {
  auto vn = vfs.lookup(path, cwd());
  if (!vn) {
    if ((flags & VFS_O_CREAT) == 0) {
      return kerr_t<int>(KError::NotFound);
    }
    auto created = vfs.create_file(path, cwd());
    if (!created) {
      return kerr_t<int>(created.error());
    }
    vn = *created;
  } else if ((flags & (VFS_O_CREAT | VFS_O_EXCL)) ==
             (VFS_O_CREAT | VFS_O_EXCL)) {
    return kerr_t<int>(KError::Exist);
  }
  if (vn->kind() == VnodeKind::Dir) {
    return kerr_t<int>(KError::Inval); /* use opendir for directories */
  }
  if ((flags & VFS_O_TRUNC) != 0 && vn->kind() == VnodeKind::Reg) {
    if (vn->fs() != nullptr && vn->fs_id() != 0) {
      (void)vn->fs()->truncate(vn->fs_id(), 0);
    } else {
      vn->truncate();
    }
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

KStatus FdTable::mkdir(std::string_view path) {
  return vfs.mkdir(path, cwd());
}

KStatus FdTable::symlink(std::string_view target, std::string_view link) {
  return vfs.symlink(target, link, cwd());
}

KStatus FdTable::hardlink(std::string_view target, std::string_view link) {
  return vfs.hardlink(target, link, cwd());
}

KResult<int64_t> FdTable::readlink(std::string_view path, uintptr_t buf_uaddr,
                                   size_t buflen) {
  return vfs.readlink(path, buf_uaddr, buflen, cwd());
}

KStatus FdTable::unlink(std::string_view path) {
  return vfs.unlink(path, cwd());
}

KStatus FdTable::rename(std::string_view from, std::string_view to) {
  return vfs.rename(from, to, cwd());
}

KStatus FdTable::status(std::string_view path, bool follow,
                        uintptr_t status_uaddr) {
  if (status_uaddr == 0) {
    return kerr(KError::Inval);
  }
  DaveWireStatus wire{};
  if (auto st = vfs.status(path, follow, &wire, cwd()); !st) {
    return st;
  }
  if (!UAccess::copyout(status_uaddr, &wire, sizeof(wire))) {
    return kerr(KError::Fault);
  }
  return kok();
}

KStatus FdTable::fstatus(int fd, uintptr_t status_uaddr) {
  File* f = get(fd);
  if (f == nullptr || status_uaddr == 0) {
    return kerr(KError::Inval);
  }
  DaveWireStatus wire{};
  if (auto st = f->fill_status(&wire); !st) {
    return st;
  }
  if (!UAccess::copyout(status_uaddr, &wire, sizeof(wire))) {
    return kerr(KError::Fault);
  }
  return kok();
}

KStatus FdTable::chmod(std::string_view path, uint32_t mode, bool follow) {
  return vfs.set_permissions(path, mode, follow, cwd());
}

KStatus FdTable::set_mtime(std::string_view path, int64_t ns) {
  return vfs.set_mtime_ns(path, ns, cwd());
}

KStatus FdTable::chdir(std::string_view path) {
  auto vn = vfs.lookup(path, cwd());
  if (!vn) {
    return kerr(KError::NotFound);
  }
  if (vn->kind() != VnodeKind::Dir) {
    return kerr(KError::Inval);
  }
  cwd_ = std::move(vn);
  return kok();
}

KStatus FdTable::getcwd(uintptr_t user_buf, size_t buflen) {
  if (cwd() == nullptr || buflen == 0) {
    return kerr(KError::Inval);
  }
  char tmp[VFS_NAME_MAX];
  if (auto st = vfs.format_path(cwd(), tmp, sizeof(tmp)); !st) {
    return st;
  }
  size_t n = 0;
  while (tmp[n] != '\0') {
    n++;
  }
  if (n + 1 > buflen) {
    return kerr(KError::Nomem);
  }
  if (!UAccess::copyout(user_buf, tmp, n + 1)) {
    return kerr(KError::Fault);
  }
  return kok();
}

KResult<int> FdTable::opendir(std::string_view path) {
  auto vn = vfs.lookup(path, cwd());
  if (!vn) {
    return kerr_t<int>(KError::NotFound);
  }
  if (vn->kind() != VnodeKind::Dir) {
    return kerr_t<int>(KError::Inval);
  }
  int fd = alloc_fd();
  if (fd < 0) {
    return kerr_t<int>(KError::Nomem);
  }
  auto f = File::open(std::move(vn), VFS_O_RDONLY);
  if (!f) {
    return kerr_t<int>(KError::Inval);
  }
  fds_[static_cast<size_t>(fd)] = std::move(f);
  return fd;
}

KResult<int64_t> FdTable::readdir(int fd, uintptr_t entry_uaddr) {
  File* f = get(fd);
  if (f == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  return f->readdir(entry_uaddr);
}

KStatus FdTable::closedir(int fd) { return close(fd); }

KStatus FdTable::close(int fd) {
  if (get(fd) == nullptr) {
    return kerr(KError::Inval);
  }
  fds_[static_cast<size_t>(fd)].reset();
  return kok();
}

KStatus FdTable::ftruncate(int fd, int64_t length) {
  if (length < 0 || static_cast<uint64_t>(length) > VFS_REG_MAX) {
    return kerr(KError::Inval);
  }
  File* f = get(fd);
  if (f == nullptr) {
    return kerr(KError::Inval);
  }
  Vnode* vn = f->vnode();
  if (vn == nullptr || vn->kind() != VnodeKind::Reg) {
    return kerr(KError::Inval);
  }
  if (vn->fs() != nullptr && vn->fs_id() != 0) {
    return vn->fs()->truncate(vn->fs_id(), static_cast<uint32_t>(length));
  }
  return vn->resize(static_cast<size_t>(length));
}

KResult<int> FdTable::dup(int oldfd) {
  if (get(oldfd) == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  int nfd = alloc_fd();
  if (nfd < 0) {
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(nfd)] = fds_[static_cast<size_t>(oldfd)];
  return nfd;
}

KResult<int> FdTable::dup2(int oldfd, int newfd) {
  if (get(oldfd) == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  if (newfd < 0 || static_cast<size_t>(newfd) >= VFS_MAX_FDS) {
    return kerr_t<int>(KError::Inval);
  }
  if (oldfd == newfd) {
    return newfd;
  }
  while (fds_.size() <= static_cast<size_t>(newfd)) {
    if (!fds_.try_emplace_back()) {
      return kerr_t<int>(KError::Nomem);
    }
  }
  fds_[static_cast<size_t>(newfd)] = fds_[static_cast<size_t>(oldfd)];
  return newfd;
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
  if (ep == nullptr || maxevents <= 0 ||
      maxevents > static_cast<int>(DAVEOS_EPOLL_WAIT_MAX) ||
      events_uaddr == 0) {
    return kerr_t<int>(KError::Inval);
  }

  auto* local = new (std::nothrow) DaveEpollEvent[static_cast<size_t>(maxevents)];
  if (local == nullptr) {
    return kerr_t<int>(KError::Nomem);
  }
  std::unique_ptr<DaveEpollEvent[]> local_owner(local);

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
    PollWaiter* waiters = nullptr;
    std::unique_ptr<PollWaiter[]> waiters_owner;
    if (nitems > 0) {
      waiters = new (std::nothrow) PollWaiter[nitems];
      if (waiters == nullptr) {
        return kerr_t<int>(KError::Nomem);
      }
      waiters_owner.reset(waiters);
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

namespace {

KStatus copy_unix_addr(uintptr_t addr_uaddr, uint32_t addrlen, UnixAddr* out) {
  if (out == nullptr || addrlen < sizeof(uint16_t) + 1) {
    return kerr(KError::Inval);
  }
  *out = UnixAddr{};
  uint16_t family = 0;
  if (!UAccess::copyin(&family, addr_uaddr, sizeof(family))) {
    return kerr(KError::Fault);
  }
  if (family != static_cast<uint16_t>(DAVEOS_AF_UNIX)) {
    return kerr(KError::Inval);
  }
  size_t path_bytes = addrlen - sizeof(uint16_t);
  if (path_bytes > DAVEOS_UNIX_PATH_MAX) {
    path_bytes = DAVEOS_UNIX_PATH_MAX;
  }
  char raw[DAVEOS_UNIX_PATH_MAX];
  memset(raw, 0, sizeof(raw));
  if (path_bytes > 0 &&
      !UAccess::copyin(raw, addr_uaddr + sizeof(uint16_t), path_bytes)) {
    return kerr(KError::Fault);
  }
  if (path_bytes > 0 && raw[0] == '\0') {
    /* Abstract: sun_path[0]==NUL; name is the following bytes. */
    size_t n = path_bytes > 0 ? path_bytes - 1 : 0;
    if (n == 0 || n >= DAVEOS_UNIX_PATH_MAX) {
      return kerr(KError::Inval);
    }
    out->abstract = true;
    memcpy(out->bytes, raw + 1, n);
    out->len = n;
    return kok();
  }
  size_t n = 0;
  while (n < path_bytes && raw[n] != '\0') {
    n++;
  }
  if (n == 0 || n >= DAVEOS_UNIX_PATH_MAX) {
    return kerr(KError::Inval);
  }
  memcpy(out->bytes, raw, n);
  out->len = n;
  out->abstract = false;
  return kok();
}

KStatus copyout_unix_addr(uintptr_t addr_uaddr, uintptr_t addrlen_uaddr,
                          const UnixAddr& addr) {
  if (addr_uaddr == 0 || addrlen_uaddr == 0) {
    return kok();
  }
  uint32_t cap = 0;
  if (!UAccess::copyin(&cap, addrlen_uaddr, sizeof(cap))) {
    return kerr(KError::Fault);
  }
  if (cap < sizeof(uint16_t)) {
    return kerr(KError::Inval);
  }
  uint16_t family = static_cast<uint16_t>(DAVEOS_AF_UNIX);
  char raw[DAVEOS_UNIX_PATH_MAX]{};
  size_t path_bytes = 0;
  if (addr.abstract) {
    if (addr.len + 1 > DAVEOS_UNIX_PATH_MAX) {
      return kerr(KError::Inval);
    }
    raw[0] = '\0';
    memcpy(raw + 1, addr.bytes, addr.len);
    path_bytes = addr.len + 1;
  } else {
    if (addr.len + 1 > DAVEOS_UNIX_PATH_MAX) {
      return kerr(KError::Inval);
    }
    memcpy(raw, addr.bytes, addr.len);
    raw[addr.len] = '\0';
    path_bytes = addr.len + 1;
  }
  uint32_t want =
      static_cast<uint32_t>(sizeof(uint16_t) + path_bytes);
  uint32_t copy_paths =
      path_bytes > (cap - sizeof(uint16_t)) ? (cap - sizeof(uint16_t))
                                            : static_cast<uint32_t>(path_bytes);
  if (!UAccess::copyout(addr_uaddr, &family, sizeof(family))) {
    return kerr(KError::Fault);
  }
  if (copy_paths > 0 &&
      !UAccess::copyout(addr_uaddr + sizeof(uint16_t), raw, copy_paths)) {
    return kerr(KError::Fault);
  }
  if (!UAccess::copyout(addrlen_uaddr, &want, sizeof(want))) {
    return kerr(KError::Fault);
  }
  return kok();
}

/* Guest msghdr (LP64) — matches libc/include/sys/socket.h. */
struct GuestMsghdr {
  uint64_t msg_name;
  uint32_t msg_namelen;
  int32_t msg_pad;
  uint64_t msg_iov;
  uint64_t msg_iovlen;
  uint64_t msg_control;
  uint64_t msg_controllen;
  int32_t msg_flags;
};

struct GuestIovec {
  uint64_t iov_base;
  uint64_t iov_len;
};

struct GuestCmsghdr {
  uint64_t cmsg_len;
  int32_t cmsg_level;
  int32_t cmsg_type;
};

}  // namespace

KResult<int> FdTable::socket(int domain, int type, int protocol) {
  if (domain != DAVEOS_AF_UNIX || protocol != 0) {
    return kerr_t<int>(KError::Inval);
  }
  UnixSock::Kind kind;
  if (type == DAVEOS_SOCK_STREAM) {
    kind = UnixSock::Kind::Stream;
  } else if (type == DAVEOS_SOCK_DGRAM) {
    kind = UnixSock::Kind::Dgram;
  } else {
    return kerr_t<int>(KError::Inval);
  }
  auto sock = UnixSock::create(kind);
  if (!sock) {
    return kerr_t<int>(KError::Nomem);
  }
  auto f = File::open_unix(std::move(sock));
  if (!f) {
    return kerr_t<int>(KError::Nomem);
  }
  int fd = alloc_fd();
  if (fd < 0) {
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd)] = std::move(f);
  return fd;
}

KResult<int> FdTable::socketpair(int domain, int type, int protocol,
                                 uintptr_t fds_uaddr) {
  if (domain != DAVEOS_AF_UNIX || protocol != 0) {
    return kerr_t<int>(KError::Inval);
  }
  std::unique_ptr<UnixSock> a;
  std::unique_ptr<UnixSock> b;
  KStatus st = kok();
  if (type == DAVEOS_SOCK_STREAM) {
    st = UnixSock::make_stream_pair(&a, &b);
  } else if (type == DAVEOS_SOCK_DGRAM) {
    st = UnixSock::make_dgram_pair(&a, &b);
  } else {
    return kerr_t<int>(KError::Inval);
  }
  if (!st) {
    return kerr_t<int>(st.error());
  }
  auto fa = File::open_unix(std::move(a));
  auto fb = File::open_unix(std::move(b));
  if (!fa || !fb) {
    return kerr_t<int>(KError::Nomem);
  }
  int fd0 = alloc_fd();
  if (fd0 < 0) {
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd0)] = std::move(fa);
  int fd1 = alloc_fd();
  if (fd1 < 0) {
    fds_[static_cast<size_t>(fd0)].reset();
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(fd1)] = std::move(fb);
  int32_t out[2] = {fd0, fd1};
  if (!UAccess::copyout(fds_uaddr, out, sizeof(out))) {
    fds_[static_cast<size_t>(fd0)].reset();
    fds_[static_cast<size_t>(fd1)].reset();
    return kerr_t<int>(KError::Fault);
  }
  return 0;
}

KStatus FdTable::bind(int fd, uintptr_t addr_uaddr, uint32_t addrlen) {
  File* f = get(fd);
  UnixSock* sock = f != nullptr ? f->unix_sock() : nullptr;
  if (sock == nullptr) {
    return kerr(KError::Inval);
  }
  UnixAddr addr{};
  if (auto st = copy_unix_addr(addr_uaddr, addrlen, &addr); !st) {
    return st;
  }
  return sock->bind(addr);
}

KStatus FdTable::listen(int fd, int backlog) {
  File* f = get(fd);
  UnixSock* sock = f != nullptr ? f->unix_sock() : nullptr;
  if (sock == nullptr) {
    return kerr(KError::Inval);
  }
  return sock->listen(backlog);
}

KResult<int> FdTable::accept(int fd, uintptr_t addr_uaddr,
                             uintptr_t addrlen_uaddr) {
  File* f = get(fd);
  UnixSock* sock = f != nullptr ? f->unix_sock() : nullptr;
  if (sock == nullptr) {
    return kerr_t<int>(KError::Inval);
  }
  auto peer = sock->accept();
  if (!peer) {
    return kerr_t<int>(peer.error());
  }
  if (auto st = copyout_unix_addr(addr_uaddr, addrlen_uaddr,
                                  sock->local_addr());
      !st) {
    return kerr_t<int>(st.error());
  }
  auto nf = File::open_unix(std::move(*peer));
  if (!nf) {
    return kerr_t<int>(KError::Nomem);
  }
  int nfd = alloc_fd();
  if (nfd < 0) {
    return kerr_t<int>(KError::Nomem);
  }
  fds_[static_cast<size_t>(nfd)] = std::move(nf);
  return nfd;
}

KStatus FdTable::connect(int fd, uintptr_t addr_uaddr, uint32_t addrlen) {
  File* f = get(fd);
  UnixSock* sock = f != nullptr ? f->unix_sock() : nullptr;
  if (sock == nullptr) {
    return kerr(KError::Inval);
  }
  UnixAddr addr{};
  if (auto st = copy_unix_addr(addr_uaddr, addrlen, &addr); !st) {
    return st;
  }
  return sock->connect(addr);
}

KResult<int64_t> FdTable::send(int fd, uintptr_t buf, size_t len, int flags) {
  (void)flags;
  return write(fd, buf, len);
}

KResult<int64_t> FdTable::recv(int fd, uintptr_t buf, size_t len, int flags) {
  (void)flags;
  return read(fd, buf, len);
}

KResult<int64_t> FdTable::sendmsg(int fd, uintptr_t msg_uaddr, int flags) {
  (void)flags;
  File* f = get(fd);
  UnixSock* sock = f != nullptr ? f->unix_sock() : nullptr;
  if (sock == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  GuestMsghdr msg{};
  if (!UAccess::copyin(&msg, msg_uaddr, sizeof(msg))) {
    return kerr_t<int64_t>(KError::Fault);
  }

  UnixAddr dest{};
  const UnixAddr* dest_ptr = nullptr;
  if (msg.msg_name != 0 && msg.msg_namelen > 0) {
    if (auto st = copy_unix_addr(static_cast<uintptr_t>(msg.msg_name),
                                 msg.msg_namelen, &dest);
        !st) {
      return kerr_t<int64_t>(st.error());
    }
    dest_ptr = &dest;
  }

  if (msg.msg_control != 0 && msg.msg_controllen >= sizeof(GuestCmsghdr)) {
    GuestCmsghdr cmsg{};
    if (!UAccess::copyin(&cmsg, static_cast<uintptr_t>(msg.msg_control),
                         sizeof(cmsg))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    if (cmsg.cmsg_level == DAVEOS_SOL_SOCKET &&
        cmsg.cmsg_type == DAVEOS_SCM_RIGHTS &&
        cmsg.cmsg_len >= sizeof(GuestCmsghdr) + sizeof(int32_t)) {
      size_t nbytes = static_cast<size_t>(cmsg.cmsg_len) - sizeof(GuestCmsghdr);
      size_t nfds = nbytes / sizeof(int32_t);
      for (size_t i = 0; i < nfds; i++) {
        int32_t pass_fd = -1;
        if (!UAccess::copyin(
                &pass_fd,
                static_cast<uintptr_t>(msg.msg_control) + sizeof(GuestCmsghdr) +
                    i * sizeof(int32_t),
                sizeof(pass_fd))) {
          return kerr_t<int64_t>(KError::Fault);
        }
        File* payload = get(pass_fd);
        if (payload == nullptr) {
          return kerr_t<int64_t>(KError::Inval);
        }
        if (auto st = sock->send_file(payload); !st) {
          return kerr_t<int64_t>(st.error());
        }
      }
    }
  }

  if (sock->kind() == UnixSock::Kind::Dgram) {
    uint8_t stack[DAVEOS_UNIX_DGRAM_MAX];
    size_t total = 0;
    for (uint64_t i = 0; i < msg.msg_iovlen; i++) {
      GuestIovec iov{};
      if (!UAccess::copyin(&iov, static_cast<uintptr_t>(msg.msg_iov) +
                                      i * sizeof(GuestIovec),
                           sizeof(iov))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      if (iov.iov_len == 0) {
        continue;
      }
      if (total + static_cast<size_t>(iov.iov_len) > sizeof(stack)) {
        return kerr_t<int64_t>(KError::Inval);
      }
      if (!UAccess::copyin(stack + total, static_cast<uintptr_t>(iov.iov_base),
                           static_cast<size_t>(iov.iov_len))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      total += static_cast<size_t>(iov.iov_len);
    }
    return sock->sendto_kbuf(stack, total, dest_ptr);
  }

  int64_t total = 0;
  for (uint64_t i = 0; i < msg.msg_iovlen; i++) {
    GuestIovec iov{};
    if (!UAccess::copyin(&iov, static_cast<uintptr_t>(msg.msg_iov) +
                                    i * sizeof(GuestIovec),
                         sizeof(iov))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    if (iov.iov_len == 0) {
      continue;
    }
    auto n = sock->write(static_cast<uintptr_t>(iov.iov_base),
                         static_cast<size_t>(iov.iov_len));
    if (!n) {
      return n;
    }
    total += *n;
    if (static_cast<size_t>(*n) < static_cast<size_t>(iov.iov_len)) {
      break;
    }
  }
  return total;
}

KResult<int64_t> FdTable::recvmsg(int fd, uintptr_t msg_uaddr, int flags) {
  (void)flags;
  File* f = get(fd);
  UnixSock* sock = f != nullptr ? f->unix_sock() : nullptr;
  if (sock == nullptr) {
    return kerr_t<int64_t>(KError::Inval);
  }
  GuestMsghdr msg{};
  if (!UAccess::copyin(&msg, msg_uaddr, sizeof(msg))) {
    return kerr_t<int64_t>(KError::Fault);
  }

  UnixAddr src{};
  UnixAddr* src_ptr =
      (msg.msg_name != 0 && msg.msg_namelen > 0) ? &src : nullptr;

  int64_t total = 0;
  if (sock->kind() == UnixSock::Kind::Dgram) {
    /* First iovec receives the whole datagram (truncate if short). */
    if (msg.msg_iovlen == 0) {
      return kerr_t<int64_t>(KError::Inval);
    }
    GuestIovec iov{};
    if (!UAccess::copyin(&iov, static_cast<uintptr_t>(msg.msg_iov),
                         sizeof(iov))) {
      return kerr_t<int64_t>(KError::Fault);
    }
    auto n = sock->recvfrom(static_cast<uintptr_t>(iov.iov_base),
                            static_cast<size_t>(iov.iov_len), src_ptr);
    if (!n) {
      return n;
    }
    total = *n;
    if (src_ptr != nullptr) {
      if (auto st = copyout_unix_addr(static_cast<uintptr_t>(msg.msg_name),
                                      msg_uaddr + offsetof(GuestMsghdr,
                                                           msg_namelen),
                                      src);
          !st) {
        return kerr_t<int64_t>(st.error());
      }
    }
  } else {
    for (uint64_t i = 0; i < msg.msg_iovlen; i++) {
      GuestIovec iov{};
      if (!UAccess::copyin(&iov, static_cast<uintptr_t>(msg.msg_iov) +
                                      i * sizeof(GuestIovec),
                           sizeof(iov))) {
        return kerr_t<int64_t>(KError::Fault);
      }
      if (iov.iov_len == 0) {
        continue;
      }
      auto n = sock->read(static_cast<uintptr_t>(iov.iov_base),
                          static_cast<size_t>(iov.iov_len));
      if (!n) {
        return n;
      }
      total += *n;
      if (*n == 0 ||
          static_cast<size_t>(*n) < static_cast<size_t>(iov.iov_len)) {
        break;
      }
    }
  }

  if (msg.msg_control != 0 && msg.msg_controllen >= sizeof(GuestCmsghdr) + 4) {
    auto got = sock->recv_file();
    if (got) {
      auto installed = adopt_file(*got);
      if (installed) {
        GuestCmsghdr cmsg{};
        cmsg.cmsg_len = sizeof(GuestCmsghdr) + sizeof(int32_t);
        cmsg.cmsg_level = DAVEOS_SOL_SOCKET;
        cmsg.cmsg_type = DAVEOS_SCM_RIGHTS;
        int32_t new_fd = *installed;
        if (!UAccess::copyout(static_cast<uintptr_t>(msg.msg_control), &cmsg,
                              sizeof(cmsg)) ||
            !UAccess::copyout(static_cast<uintptr_t>(msg.msg_control) +
                                  sizeof(GuestCmsghdr),
                              &new_fd, sizeof(new_fd))) {
          return kerr_t<int64_t>(KError::Fault);
        }
        uint64_t clen = cmsg.cmsg_len;
        if (!UAccess::copyout(msg_uaddr + offsetof(GuestMsghdr, msg_controllen),
                              &clen, sizeof(clen))) {
          return kerr_t<int64_t>(KError::Fault);
        }
      }
    } else if (got.error() != KError::NotFound &&
               got.error() != KError::Again &&
               got.error() != KError::Inval) {
      return kerr_t<int64_t>(got.error());
    }
  }
  return total;
}

KStatus FdTable::shutdown(int fd, int how) {
  File* f = get(fd);
  UnixSock* sock = f != nullptr ? f->unix_sock() : nullptr;
  if (sock == nullptr) {
    return kerr(KError::Inval);
  }
  return sock->shutdown(how);
}

KStatus FdTable::getsockopt(int fd, int level, int optname,
                            uintptr_t optval_uaddr, uintptr_t optlen_uaddr) {
  File* f = get(fd);
  UnixSock* sock = f != nullptr ? f->unix_sock() : nullptr;
  if (sock == nullptr) {
    return kerr(KError::Inval);
  }
  if (level != DAVEOS_SOL_SOCKET || optname != DAVEOS_SO_PEERCRED) {
    return kerr(KError::Inval);
  }
  uint32_t len = 0;
  if (!UAccess::copyin(&len, optlen_uaddr, sizeof(len))) {
    return kerr(KError::Fault);
  }
  if (len < sizeof(DaveosUcred)) {
    return kerr(KError::Inval);
  }
  DaveosUcred cred{};
  cred.pid = sock->peer_pid();
  cred.uid = 0;
  cred.gid = 0;
  if (!UAccess::copyout(optval_uaddr, &cred, sizeof(cred))) {
    return kerr(KError::Fault);
  }
  len = sizeof(DaveosUcred);
  if (!UAccess::copyout(optlen_uaddr, &len, sizeof(len))) {
    return kerr(KError::Fault);
  }
  return kok();
}

KStatus FdTable::setsockopt(int fd, int level, int optname,
                            uintptr_t optval_uaddr, uint32_t optlen) {
  (void)optval_uaddr;
  (void)optlen;
  File* f = get(fd);
  if (f == nullptr || f->unix_sock() == nullptr) {
    return kerr(KError::Inval);
  }
  if (level == DAVEOS_SOL_SOCKET && (optname == 2 || optname == 15)) {
    return kok(); /* SO_REUSEADDR / SO_REUSEPORT no-ops */
  }
  return kok();
}
