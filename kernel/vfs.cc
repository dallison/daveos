#include "vfs.h"

#include "process.h"
#include "thread.h"
#include "uaccess.h"
#include "uart.h"
#include "userimg.h"
#include "vmm.h"

#include <new>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

namespace {

const char k_msg[] = "vfs hello\n";

const char* path_basename(const char* path) {
  if (path == nullptr) {
    return nullptr;
  }
  while (*path == '/') {
    path++;
  }
  return path;
}

}  // namespace

Vnode* Vnode::create(VnodeKind kind, const char* name, const void* data,
                     size_t size) {
  if (name == nullptr) {
    return nullptr;
  }
  void* mem = malloc(sizeof(Vnode));
  if (mem == nullptr) {
    return nullptr;
  }
  Vnode* vn = new (mem) Vnode();
  vn->kind_ = kind;
  vn->ref_ = 1;
  vn->data_ = static_cast<const uint8_t*>(data);
  vn->size_ = size;
  vn->name_ = name;
  return vn;
}

void Vnode::ref() { ref_++; }

void Vnode::put() {
  ref_--;
  if (ref_ <= 0) {
    this->~Vnode();
    free(this);
  }
}

Pipe* Pipe::create() {
  void* mem = malloc(sizeof(Pipe));
  if (mem == nullptr) {
    return nullptr;
  }
  return new (mem) Pipe();
}

void Pipe::destroy(Pipe* pipe) {
  if (pipe == nullptr) {
    return;
  }
  pipe->~Pipe();
  free(pipe);
}

void Pipe::maybe_free() {
  if (nreaders_ > 0 || nwriters_ > 0 || reader_wait_ != nullptr ||
      writer_wait_ != nullptr) {
    return;
  }
  destroy(this);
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

void Pipe::finish_reader(long result) {
  if (reader_wait_ == nullptr) {
    return;
  }
  Thread* t = reader_wait_;
  reader_wait_ = nullptr;
  reader_proc_ = nullptr;
  reader_buf_ = 0;
  reader_len_ = 0;
  if (t->sp != nullptr) {
    t->sp->x[0] = static_cast<uint64_t>(result);
  }
  scheduler.wake(t);
}

void Pipe::finish_writer(long result) {
  if (writer_wait_ == nullptr) {
    return;
  }
  Thread* t = writer_wait_;
  writer_wait_ = nullptr;
  writer_proc_ = nullptr;
  writer_buf_ = 0;
  writer_len_ = 0;
  if (t->sp != nullptr) {
    t->sp->x[0] = static_cast<uint64_t>(result);
  }
  scheduler.wake(t);
}

long Pipe::copy_out(uintptr_t user_buf, size_t len) {
  size_t n = len < used_ ? len : used_;
  if (n == 0) {
    return 0;
  }
  size_t first = PIPE_CAP - head_;
  if (first > n) {
    first = n;
  }
  if (UAccess::copyout(user_buf, buf_ + head_, first) != 0) {
    return -1;
  }
  if (first < n) {
    if (UAccess::copyout(user_buf + first, buf_, n - first) != 0) {
      return -1;
    }
  }
  head_ = (head_ + n) % PIPE_CAP;
  used_ -= n;
  return static_cast<long>(n);
}

long Pipe::copy_in(uintptr_t user_buf, size_t len) {
  size_t space = PIPE_CAP - used_;
  size_t n = len < space ? len : space;
  if (n == 0) {
    return 0;
  }
  size_t tail = (head_ + used_) % PIPE_CAP;
  size_t first = PIPE_CAP - tail;
  if (first > n) {
    first = n;
  }
  if (UAccess::copyin(buf_ + tail, user_buf, first) != 0) {
    return -1;
  }
  if (first < n) {
    if (UAccess::copyin(buf_, user_buf + first, n - first) != 0) {
      return -1;
    }
  }
  used_ += n;
  return static_cast<long>(n);
}

void Pipe::try_complete_reader() {
  if (reader_wait_ == nullptr) {
    return;
  }
  Process* saved = Process::current;
  activate_proc(reader_proc_);
  long n;
  if (used_ > 0) {
    n = copy_out(reader_buf_, reader_len_);
  } else if (nwriters_ == 0) {
    n = 0; /* EOF */
  } else {
    restore_as(saved);
    return; /* still blocking */
  }
  restore_as(saved);
  if (n < 0) {
    finish_reader(n);
    return;
  }
  finish_reader(n);
  try_complete_writer();
}

void Pipe::try_complete_writer() {
  if (writer_wait_ == nullptr) {
    return;
  }
  if (nreaders_ == 0) {
    finish_writer(-1);
    return;
  }
  Process* saved = Process::current;
  activate_proc(writer_proc_);
  long n = copy_in(writer_buf_, writer_len_);
  restore_as(saved);
  if (n < 0) {
    finish_writer(n);
    return;
  }
  if (n == 0) {
    return; /* still full; keep waiting */
  }
  finish_writer(n);
  try_complete_reader();
}

void Pipe::attach_reader() { nreaders_++; }

void Pipe::attach_writer() { nwriters_++; }

void Pipe::detach_reader() {
  if (nreaders_ > 0) {
    nreaders_--;
  }
  if (nreaders_ == 0) {
    finish_writer(-1); /* EPIPE */
  }
  maybe_free();
}

void Pipe::detach_writer() {
  if (nwriters_ > 0) {
    nwriters_--;
  }
  if (nwriters_ == 0) {
    try_complete_reader(); /* EOF for blocked readers */
  }
  maybe_free();
}

long Pipe::read(uintptr_t user_buf, size_t len) {
  if (len == 0) {
    return 0;
  }
  if (used_ > 0) {
    long n = copy_out(user_buf, len);
    if (n > 0) {
      try_complete_writer();
    }
    return n;
  }
  if (nwriters_ == 0) {
    return 0;
  }
  if (reader_wait_ != nullptr || scheduler.current == nullptr ||
      Process::current == nullptr) {
    return -1;
  }
  reader_wait_ = scheduler.current;
  reader_proc_ = Process::current;
  reader_buf_ = user_buf;
  reader_len_ = len;
  scheduler.current->state = THREAD_WAITING;
  return VFS_IO_BLOCK;
}

long Pipe::write(uintptr_t user_buf, size_t len) {
  if (len == 0) {
    return 0;
  }
  if (nreaders_ == 0) {
    return -1;
  }
  long n = copy_in(user_buf, len);
  if (n < 0) {
    return n;
  }
  if (n > 0) {
    try_complete_reader();
    return n;
  }
  if (writer_wait_ != nullptr || scheduler.current == nullptr ||
      Process::current == nullptr) {
    return -1;
  }
  writer_wait_ = scheduler.current;
  writer_proc_ = Process::current;
  writer_buf_ = user_buf;
  writer_len_ = len;
  scheduler.current->state = THREAD_WAITING;
  return VFS_IO_BLOCK;
}

File* File::open(Vnode* vnode, int flags) {
  if (vnode == nullptr) {
    return nullptr;
  }
  int acc = flags & VFS_O_ACCMODE;
  if (vnode->kind() == VNODE_REG && acc != VFS_O_RDONLY) {
    return nullptr; /* ramfs files are read-only for now */
  }
  void* mem = malloc(sizeof(File));
  if (mem == nullptr) {
    return nullptr;
  }
  File* f = new (mem) File();
  vnode->ref();
  f->vnode_ = vnode;
  f->offset_ = 0;
  f->flags_ = flags;
  f->ref_ = 1;
  return f;
}

File* File::open_pipe(Pipe* pipe, bool write_end) {
  if (pipe == nullptr) {
    return nullptr;
  }
  void* mem = malloc(sizeof(File));
  if (mem == nullptr) {
    return nullptr;
  }
  File* f = new (mem) File();
  if (write_end) {
    pipe->attach_writer();
  } else {
    pipe->attach_reader();
  }
  f->pipe_ = pipe;
  f->pipe_write_ = write_end;
  f->flags_ = write_end ? VFS_O_WRONLY : VFS_O_RDONLY;
  f->ref_ = 1;
  return f;
}

File* File::dup() {
  ref_++;
  return this;
}

void File::put() {
  ref_--;
  if (ref_ > 0) {
    return;
  }
  if (pipe_ != nullptr) {
    if (pipe_write_) {
      pipe_->detach_writer();
    } else {
      pipe_->detach_reader();
    }
    pipe_ = nullptr;
  }
  if (vnode_ != nullptr) {
    vnode_->put();
    vnode_ = nullptr;
  }
  this->~File();
  free(this);
}

long File::read(uintptr_t user_buf, size_t len) {
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_WRONLY) {
    return -1;
  }
  if (len == 0) {
    return 0;
  }
  if (pipe_ != nullptr) {
    return pipe_->read(user_buf, len);
  }
  if (vnode_ == nullptr) {
    return -1;
  }

  if (vnode_->kind() == VNODE_CONSOLE) {
    return 0; /* no keyboard input yet */
  }
  if (vnode_->kind() != VNODE_REG || vnode_->data() == nullptr) {
    return -1;
  }
  if (offset_ >= vnode_->size()) {
    return 0;
  }
  size_t avail = vnode_->size() - offset_;
  size_t n = len < avail ? len : avail;
  if (UAccess::copyout(user_buf, vnode_->data() + offset_, n) != 0) {
    return -1;
  }
  offset_ += n;
  return static_cast<long>(n);
}

long File::write(uintptr_t user_buf, size_t len) {
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_RDONLY) {
    return -1;
  }
  if (len == 0) {
    return 0;
  }
  if (pipe_ != nullptr) {
    return pipe_->write(user_buf, len);
  }
  if (vnode_ == nullptr) {
    return -1;
  }
  if (vnode_->kind() != VNODE_CONSOLE) {
    return -1; /* ramfs is read-only */
  }

  char tmp[128];
  size_t done = 0;
  while (done < len) {
    size_t chunk = len - done;
    if (chunk > sizeof(tmp)) {
      chunk = sizeof(tmp);
    }
    if (UAccess::copyin(tmp, user_buf + done, chunk) != 0) {
      return -1;
    }
    uart.write(tmp, chunk);
    done += chunk;
  }
  return static_cast<long>(len);
}

Vnode* Vfs::add(VnodeKind kind, const char* name, const void* data,
                size_t size) {
  if (node_count_ >= VFS_MAX_FILES) {
    return nullptr;
  }
  Vnode* vn = Vnode::create(kind, name, data, size);
  if (vn == nullptr) {
    return nullptr;
  }
  nodes_[node_count_++] = vn;
  return vn;
}

void Vfs::init() {
  node_count_ = 0;
  console_ = add(VNODE_CONSOLE, "console", nullptr, 0);
  add(VNODE_REG, "msg", k_msg, sizeof(k_msg) - 1u);

  size_t n = UserImages::count();
  for (size_t i = 0; i < n; i++) {
    const UserImage* img = UserImages::at(i);
    if (img != nullptr) {
      add(VNODE_REG, img->name, img->data, img->len);
    }
  }
}

Vnode* Vfs::lookup(const char* path) const {
  const char* name = path_basename(path);
  if (name == nullptr || name[0] == '\0') {
    return nullptr;
  }
  for (size_t i = 0; i < node_count_; i++) {
    if (nodes_[i]->name() == name) {
      return nodes_[i];
    }
  }
  return nullptr;
}

Vfs vfs;

void FdTable::clear() {
  for (File* f : fds_) {
    if (f != nullptr) {
      f->put();
    }
  }
  fds_.clear();
}

int FdTable::alloc_fd() {
  for (size_t i = 0; i < fds_.size(); i++) {
    if (fds_[i] == nullptr) {
      return static_cast<int>(i);
    }
  }
  fds_.push_back(nullptr);
  return static_cast<int>(fds_.size() - 1);
}

File* FdTable::get(int fd) const {
  if (fd < 0 || static_cast<size_t>(fd) >= fds_.size()) {
    return nullptr;
  }
  return fds_[fd];
}

int FdTable::init_stdio() {
  clear();
  Vnode* con = vfs.console();
  if (con == nullptr) {
    return -1;
  }
  fds_.assign(3, nullptr);
  for (int fd = 0; fd < 3; fd++) {
    int flags = (fd == 0) ? VFS_O_RDONLY : VFS_O_WRONLY;
    File* f = File::open(con, flags);
    if (f == nullptr) {
      clear();
      return -1;
    }
    fds_[static_cast<size_t>(fd)] = f;
  }
  return 0;
}

int FdTable::clone_from(const FdTable& src) {
  clear();
  fds_.assign(src.fds_.size(), nullptr);
  for (size_t i = 0; i < src.fds_.size(); i++) {
    if (src.fds_[i] != nullptr) {
      fds_[i] = src.fds_[i]->dup();
    }
  }
  return 0;
}

long FdTable::open(const char* path, int flags) {
  Vnode* vn = vfs.lookup(path);
  if (vn == nullptr) {
    return -1;
  }
  int fd = alloc_fd();
  if (fd < 0) {
    return -1;
  }
  File* f = File::open(vn, flags);
  if (f == nullptr) {
    return -1;
  }
  fds_[static_cast<size_t>(fd)] = f;
  return fd;
}

long FdTable::close(int fd) {
  File* f = get(fd);
  if (f == nullptr) {
    return -1;
  }
  fds_[static_cast<size_t>(fd)] = nullptr;
  f->put();
  return 0;
}

long FdTable::read(int fd, uintptr_t user_buf, size_t len) {
  File* f = get(fd);
  if (f == nullptr) {
    return -1;
  }
  return f->read(user_buf, len);
}

long FdTable::write(int fd, uintptr_t user_buf, size_t len) {
  File* f = get(fd);
  if (f == nullptr) {
    return -1;
  }
  return f->write(user_buf, len);
}

long FdTable::pipe(uintptr_t user_fds) {
  Pipe* p = Pipe::create();
  if (p == nullptr) {
    return -1;
  }
  File* r = File::open_pipe(p, false);
  File* w = File::open_pipe(p, true);
  if (r == nullptr || w == nullptr) {
    if (r != nullptr) {
      r->put();
    }
    if (w != nullptr) {
      w->put();
    }
    /* open_pipe failure before attach: drop the unused pipe. */
    if (r == nullptr && w == nullptr) {
      Pipe::destroy(p);
    }
    return -1;
  }

  int fd0 = alloc_fd();
  if (fd0 < 0) {
    r->put();
    w->put();
    return -1;
  }
  fds_[static_cast<size_t>(fd0)] = r;

  int fd1 = alloc_fd();
  if (fd1 < 0) {
    fds_[static_cast<size_t>(fd0)] = nullptr;
    r->put();
    w->put();
    return -1;
  }
  fds_[static_cast<size_t>(fd1)] = w;

  int out[2] = {fd0, fd1};
  if (UAccess::copyout(user_fds, out, sizeof(out)) != 0) {
    fds_[static_cast<size_t>(fd0)] = nullptr;
    fds_[static_cast<size_t>(fd1)] = nullptr;
    r->put();
    w->put();
    return -1;
  }
  return 0;
}
