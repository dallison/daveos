#include "vfs.h"

#include "uaccess.h"
#include "uart.h"
#include "userimg.h"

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

File* File::dup() {
  ref_++;
  return this;
}

void File::put() {
  ref_--;
  if (ref_ > 0) {
    return;
  }
  if (vnode_ != nullptr) {
    vnode_->put();
    vnode_ = nullptr;
  }
  this->~File();
  free(this);
}

long File::read(uintptr_t user_buf, size_t len) {
  if (vnode_ == nullptr) {
    return -1;
  }
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_WRONLY) {
    return -1;
  }
  if (len == 0) {
    return 0;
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
  if (vnode_ == nullptr) {
    return -1;
  }
  if ((flags_ & VFS_O_ACCMODE) == VFS_O_RDONLY) {
    return -1;
  }
  if (len == 0) {
    return 0;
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
