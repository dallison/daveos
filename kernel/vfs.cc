#include "vfs.h"

#include "uaccess.h"
#include "uart.h"
#include "userimg.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

namespace {

Vnode* console_node;
Vnode* nodes[VFS_MAX_FILES];
size_t node_count;

const char k_msg[] = "vfs hello\n";

Vnode* alloc_vnode(VnodeKind kind, const char* name, const void* data,
                   size_t size) {
  if (node_count >= VFS_MAX_FILES || name == nullptr) {
    return nullptr;
  }
  Vnode* vn = static_cast<Vnode*>(malloc(sizeof(Vnode)));
  if (vn == nullptr) {
    return nullptr;
  }
  memset(vn, 0, sizeof(*vn));
  vn->kind = kind;
  vn->ref = 1; /* catalog holds one ref */
  vn->data = static_cast<const uint8_t*>(data);
  vn->size = size;
  size_t nlen = strlen(name);
  if (nlen >= VFS_NAME_MAX) {
    nlen = VFS_NAME_MAX - 1;
  }
  memcpy(vn->name, name, nlen);
  vn->name[nlen] = '\0';
  nodes[node_count++] = vn;
  return vn;
}

void vnode_ref(Vnode* vn) {
  if (vn != nullptr) {
    vn->ref++;
  }
}

void vnode_put(Vnode* vn) {
  if (vn == nullptr) {
    return;
  }
  vn->ref--;
  if (vn->ref <= 0) {
    free(vn);
  }
}

File* file_open(Vnode* vn, int flags) {
  if (vn == nullptr) {
    return nullptr;
  }
  int acc = flags & VFS_O_ACCMODE;
  if (vn->kind == VNODE_REG && acc != VFS_O_RDONLY) {
    return nullptr; /* ramfs files are read-only for now */
  }
  File* f = static_cast<File*>(malloc(sizeof(File)));
  if (f == nullptr) {
    return nullptr;
  }
  memset(f, 0, sizeof(*f));
  vnode_ref(vn);
  f->vnode = vn;
  f->offset = 0;
  f->flags = flags;
  f->ref = 1;
  return f;
}

void file_put(File* f) {
  if (f == nullptr) {
    return;
  }
  f->ref--;
  if (f->ref > 0) {
    return;
  }
  vnode_put(f->vnode);
  free(f);
}

File* file_dup(File* f) {
  if (f == nullptr) {
    return nullptr;
  }
  f->ref++;
  return f;
}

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

void Vfs::init() {
  node_count = 0;
  console_node = alloc_vnode(VNODE_CONSOLE, "console", nullptr, 0);
  alloc_vnode(VNODE_REG, "msg", k_msg, sizeof(k_msg) - 1u);

  /* Mount each embedded ELF under its catalog name (readable). */
  size_t n = UserImages::count();
  for (size_t i = 0; i < n; i++) {
    const UserImage* img = UserImages::at(i);
    if (img != nullptr) {
      alloc_vnode(VNODE_REG, img->name, img->data, img->len);
    }
  }
}

Vnode* Vfs::console() { return console_node; }

Vnode* Vfs::lookup(const char* path) {
  const char* name = path_basename(path);
  if (name == nullptr || name[0] == '\0') {
    return nullptr;
  }
  for (size_t i = 0; i < node_count; i++) {
    if (strcmp(nodes[i]->name, name) == 0) {
      return nodes[i];
    }
  }
  return nullptr;
}

void FdTable::clear() {
  for (int i = 0; i < FD_MAX; i++) {
    if (fds_[i] != nullptr) {
      file_put(fds_[i]);
      fds_[i] = nullptr;
    }
  }
}

int FdTable::alloc_fd() {
  for (int i = 0; i < FD_MAX; i++) {
    if (fds_[i] == nullptr) {
      return i;
    }
  }
  return -1;
}

File* FdTable::get(int fd) const {
  if (fd < 0 || fd >= FD_MAX) {
    return nullptr;
  }
  return fds_[fd];
}

int FdTable::init_stdio() {
  clear();
  Vnode* con = Vfs::console();
  if (con == nullptr) {
    return -1;
  }
  for (int fd = 0; fd < 3; fd++) {
    int flags = (fd == 0) ? VFS_O_RDONLY : VFS_O_WRONLY;
    File* f = file_open(con, flags);
    if (f == nullptr) {
      clear();
      return -1;
    }
    fds_[fd] = f;
  }
  return 0;
}

int FdTable::clone_from(const FdTable& src) {
  clear();
  for (int i = 0; i < FD_MAX; i++) {
    if (src.fds_[i] != nullptr) {
      fds_[i] = file_dup(src.fds_[i]);
    }
  }
  return 0;
}

long FdTable::open(const char* path, int flags) {
  Vnode* vn = Vfs::lookup(path);
  if (vn == nullptr) {
    return -1;
  }
  int fd = alloc_fd();
  if (fd < 0) {
    return -1;
  }
  File* f = file_open(vn, flags);
  if (f == nullptr) {
    return -1;
  }
  fds_[fd] = f;
  return fd;
}

long FdTable::close(int fd) {
  File* f = get(fd);
  if (f == nullptr) {
    return -1;
  }
  fds_[fd] = nullptr;
  file_put(f);
  return 0;
}

long FdTable::read(int fd, uintptr_t user_buf, size_t len) {
  File* f = get(fd);
  if (f == nullptr || f->vnode == nullptr) {
    return -1;
  }
  if ((f->flags & VFS_O_ACCMODE) == VFS_O_WRONLY) {
    return -1;
  }
  if (len == 0) {
    return 0;
  }

  Vnode* vn = f->vnode;
  if (vn->kind == VNODE_CONSOLE) {
    return 0; /* no keyboard input yet */
  }
  if (vn->kind != VNODE_REG || vn->data == nullptr) {
    return -1;
  }
  if (f->offset >= vn->size) {
    return 0;
  }
  size_t avail = vn->size - f->offset;
  size_t n = len < avail ? len : avail;
  if (UAccess::copyout(user_buf, vn->data + f->offset, n) != 0) {
    return -1;
  }
  f->offset += n;
  return static_cast<long>(n);
}

long FdTable::write(int fd, uintptr_t user_buf, size_t len) {
  File* f = get(fd);
  if (f == nullptr || f->vnode == nullptr) {
    return -1;
  }
  if ((f->flags & VFS_O_ACCMODE) == VFS_O_RDONLY) {
    return -1;
  }
  if (len == 0) {
    return 0;
  }

  Vnode* vn = f->vnode;
  if (vn->kind != VNODE_CONSOLE) {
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
