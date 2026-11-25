#ifndef DAVEOS_VFS_H_
#define DAVEOS_VFS_H_

#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

#define VFS_NAME_MAX 64 /* max path length accepted from userland */
#define VFS_MAX_FILES 32
#define PIPE_CAP 512

/* Open flags (Linux / DaveCC <fcntl.h>). */
#define VFS_O_RDONLY 0
#define VFS_O_WRONLY 1
#define VFS_O_RDWR 2
#define VFS_O_ACCMODE 3

/*
 * Returned from read/write when the caller must sched_block_switch.
 * The waiter's TrapFrame x0 is filled when the peer wakes it.
 */
#define VFS_IO_BLOCK (-3)

enum VnodeKind {
  VNODE_REG = 0,     /* immutable ramfs bytes */
  VNODE_CONSOLE = 1, /* UART */
};

struct Thread;
class Process;

/* Ring buffer shared by a pipe's read and write ends. */
class Pipe {
 public:
  static Pipe* create();
  static void destroy(Pipe* pipe);

  void attach_reader();
  void attach_writer();
  void detach_reader();
  void detach_writer();

  /* Bytes copied, 0 (EOF), -1 (EPIPE), or VFS_IO_BLOCK. */
  long read(uintptr_t user_buf, size_t len);
  long write(uintptr_t user_buf, size_t len);

 private:
  Pipe() = default;
  ~Pipe() = default;

  void maybe_free();
  long copy_out(uintptr_t user_buf, size_t len);
  long copy_in(uintptr_t user_buf, size_t len);
  void finish_reader(long result);
  void finish_writer(long result);
  void try_complete_reader();
  void try_complete_writer();
  void activate_proc(Process* proc);
  void restore_as(Process* saved);

  uint8_t buf_[PIPE_CAP]{};
  size_t head_ = 0;
  size_t used_ = 0;
  int nreaders_ = 0;
  int nwriters_ = 0;

  Thread* reader_wait_ = nullptr;
  Process* reader_proc_ = nullptr;
  uintptr_t reader_buf_ = 0;
  size_t reader_len_ = 0;

  Thread* writer_wait_ = nullptr;
  Process* writer_proc_ = nullptr;
  uintptr_t writer_buf_ = 0;
  size_t writer_len_ = 0;
};

/* Inode-like object: named bytes or the console device. */
class Vnode {
 public:
  static Vnode* create(VnodeKind kind, const char* name, const void* data,
                       size_t size);

  void ref();
  void put();

  VnodeKind kind() const { return kind_; }
  const std::string& name() const { return name_; }
  const uint8_t* data() const { return data_; }
  size_t size() const { return size_; }

 private:
  Vnode() = default;
  ~Vnode() = default;

  VnodeKind kind_ = VNODE_REG;
  int ref_ = 0;
  const uint8_t* data_ = nullptr;
  size_t size_ = 0;
  std::string name_;
};

/* Open-file description (shared across fork until the last close). */
class File {
 public:
  static File* open(Vnode* vnode, int flags);
  static File* open_pipe(Pipe* pipe, bool write_end);

  File* dup();
  void put();

  long read(uintptr_t user_buf, size_t len);
  long write(uintptr_t user_buf, size_t len);

 private:
  File() = default;

  Vnode* vnode_ = nullptr;
  Pipe* pipe_ = nullptr;
  bool pipe_write_ = false;
  size_t offset_ = 0;
  int flags_ = 0;
  int ref_ = 0;
};

/*
 * Global ramfs catalog. Constructed via init() — boot skips C++ ctors.
 */
class Vfs {
 public:
  void init();

  Vnode* lookup(const char* path) const;
  Vnode* console() const { return console_; }

 private:
  Vnode* add(VnodeKind kind, const char* name, const void* data, size_t size);

  Vnode* console_ = nullptr;
  Vnode* nodes_[VFS_MAX_FILES]{};
  size_t node_count_ = 0;
};

extern Vfs vfs;

/*
 * Per-process file-descriptor table. Stdio (0/1/2) starts on the console.
 */
class FdTable {
 public:
  FdTable() = default;
  ~FdTable() { clear(); }

  FdTable(const FdTable&) = delete;
  FdTable& operator=(const FdTable&) = delete;

  void clear();
  int init_stdio();
  int clone_from(const FdTable& src);

  long open(const char* path, int flags);
  long close(int fd);
  long read(int fd, uintptr_t user_buf, size_t len);
  long write(int fd, uintptr_t user_buf, size_t len);
  /* Creates fds[0]=read, fds[1]=write; copies int[2] to user. */
  long pipe(uintptr_t user_fds);

 private:
  int alloc_fd();
  File* get(int fd) const;

  std::vector<File*> fds_;
};

#endif /* DAVEOS_VFS_H_ */
