#pragma once

#include <linux/landlock.h>
#include <stddef.h>

struct Thread;
class Filesystem;
class Vnode;

namespace Landlock {
struct Domain;

// Linux Landlock ABI 1. REFER is implicitly denied in every layer.
enum Access : uint64_t {
  Execute = LANDLOCK_ACCESS_FS_EXECUTE,
  WriteFile = LANDLOCK_ACCESS_FS_WRITE_FILE,
  ReadFile = LANDLOCK_ACCESS_FS_READ_FILE,
  ReadDir = LANDLOCK_ACCESS_FS_READ_DIR,
  RemoveDir = LANDLOCK_ACCESS_FS_REMOVE_DIR,
  RemoveFile = LANDLOCK_ACCESS_FS_REMOVE_FILE,
  MakeChar = LANDLOCK_ACCESS_FS_MAKE_CHAR,
  MakeDir = LANDLOCK_ACCESS_FS_MAKE_DIR,
  MakeReg = LANDLOCK_ACCESS_FS_MAKE_REG,
  MakeSock = LANDLOCK_ACCESS_FS_MAKE_SOCK,
  MakeFifo = LANDLOCK_ACCESS_FS_MAKE_FIFO,
  MakeBlock = LANDLOCK_ACCESS_FS_MAKE_BLOCK,
  MakeSym = LANDLOCK_ACCESS_FS_MAKE_SYM,
};

int64_t create(uintptr_t attr, size_t size, unsigned flags);
int64_t add_rule(int fd, int type, uintptr_t attr, unsigned flags);
int64_t restrict_self(int fd, unsigned flags);
void inherit(Thread& child, const Thread& parent);
void release(Domain* domain);
void retire(Filesystem* fs, uint64_t inode);
bool active();
bool allows(const Vnode* node, uint64_t access, const Vnode* parent = nullptr);
uint64_t make_access(const Vnode* node);
}  // namespace Landlock
