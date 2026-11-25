#ifndef DAVEOS_VFS_H_
#define DAVEOS_VFS_H_

#include <stddef.h>
#include <stdint.h>

#define FD_MAX 16
#define VFS_NAME_MAX 64
#define VFS_MAX_FILES 32

/* Open flags (Linux / DaveCC <fcntl.h>). */
#define VFS_O_RDONLY 0
#define VFS_O_WRONLY 1
#define VFS_O_RDWR 2
#define VFS_O_ACCMODE 3

enum VnodeKind {
  VNODE_REG = 0,     /* immutable ramfs bytes */
  VNODE_CONSOLE = 1, /* UART */
};

struct Vnode {
  VnodeKind kind;
  int ref;
  const uint8_t* data;
  size_t size;
  char name[VFS_NAME_MAX];
};

/* Open-file description (shared across fork until close). */
struct File {
  Vnode* vnode;
  size_t offset;
  int flags;
  int ref;
};

/*
 * Per-process file-descriptor table. Stdio (0/1/2) starts on the console.
 */
class FdTable {
 public:
  void clear();
  int init_stdio();
  int clone_from(const FdTable& src);

  long open(const char* path, int flags);
  long close(int fd);
  long read(int fd, uintptr_t user_buf, size_t len);
  long write(int fd, uintptr_t user_buf, size_t len);

 private:
  int alloc_fd();
  File* get(int fd) const;

  File* fds_[FD_MAX]{};
};

namespace Vfs {
void init();
Vnode* lookup(const char* path);
Vnode* console();
}  // namespace Vfs

#endif /* DAVEOS_VFS_H_ */
