/*
 * C userland smoke test: libcdaveos + ramfs create/mkdir/chdir/readdir.
 * FS helpers call guest syscalls directly (avoid posix_fs / malloc opendir).
 */
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <syscall.h>
#include <unistd.h>

struct GuestDirEntry {
  uint32_t type;
  uint32_t reserved;
  char name[1024];
};

static int fail(int code) {
  _exit(code);
  return code;
}

static int mkdir_path(const char* path) {
  return syscall(SYS_FS_CREATE_DIRECTORY, path, 0755) < 0 ? -1 : 0;
}

static int unlink_path(const char* path) {
  return syscall(SYS_UNLINK, path) < 0 ? -1 : 0;
}

static int chdir_path(const char* path) {
  return syscall(SYS_FS_SET_CURRENT_PATH, path) < 0 ? -1 : 0;
}

static int getcwd_path(char* buf, size_t n) {
  return syscall(SYS_FS_CURRENT_PATH, buf, n) < 0 ? -1 : 0;
}

static int opendir_path(const char* path) {
  long fd = syscall(SYS_FS_OPEN_DIRECTORY, path);
  return fd < 0 ? -1 : (int)fd;
}

static int readdir_fd(int fd, struct GuestDirEntry* entry) {
  long r = syscall(SYS_FS_READ_DIRECTORY, fd, entry);
  if (r < 0) {
    return -1;
  }
  return (int)r;
}

static int closedir_fd(int fd) {
  return syscall(SYS_FS_CLOSE_DIRECTORY, fd) < 0 ? -1 : 0;
}

int main(void) {
  const char hello[] = "libc ok\n";
  if (write(1, hello, sizeof(hello) - 1) != (ssize_t)(sizeof(hello) - 1)) {
    return fail(1);
  }

  const char path[] = "scratch";
  const char payload[] = "fs write\n";
  int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (fd < 0) {
    return fail(2);
  }
  if (write(fd, payload, sizeof(payload) - 1) !=
      (ssize_t)(sizeof(payload) - 1)) {
    return fail(3);
  }
  if (close(fd) != 0) {
    return fail(4);
  }

  fd = open(path, O_RDONLY);
  if (fd < 0) {
    return fail(5);
  }
  char buf[32];
  memset(buf, 0, sizeof(buf));
  ssize_t n = read(fd, buf, sizeof(buf));
  if (n != (ssize_t)(sizeof(payload) - 1)) {
    return fail(6);
  }
  if (memcmp(buf, payload, (size_t)n) != 0) {
    return fail(7);
  }
  if (close(fd) != 0) {
    return fail(8);
  }

  const char creat_ok[] = "fs creat ok\n";
  if (write(1, creat_ok, sizeof(creat_ok) - 1) !=
      (ssize_t)(sizeof(creat_ok) - 1)) {
    return fail(9);
  }

  if (mkdir_path("/tmp") != 0) {
    return fail(10);
  }
  if (chdir_path("/tmp") != 0) {
    return fail(11);
  }
  char cwd[64];
  memset(cwd, 0, sizeof(cwd));
  if (getcwd_path(cwd, sizeof(cwd)) != 0) {
    return fail(12);
  }
  if (strcmp(cwd, "/tmp") != 0) {
    return fail(13);
  }

  const char nested[] = "note";
  const char note[] = "dir ok\n";
  fd = open(nested, O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (fd < 0) {
    return fail(14);
  }
  if (write(fd, note, sizeof(note) - 1) != (ssize_t)(sizeof(note) - 1)) {
    return fail(15);
  }
  if (close(fd) != 0) {
    return fail(16);
  }

  int dirfd = opendir_path(".");
  if (dirfd < 0) {
    return fail(17);
  }
  int saw_note = 0;
  for (;;) {
    struct GuestDirEntry ent;
    memset(&ent, 0, sizeof(ent));
    int r = readdir_fd(dirfd, &ent);
    if (r < 0) {
      return fail(18);
    }
    if (r == 0) {
      break;
    }
    if (strcmp(ent.name, "note") == 0) {
      saw_note = 1;
    }
  }
  if (closedir_fd(dirfd) != 0) {
    return fail(19);
  }
  if (!saw_note) {
    return fail(20);
  }

  if (unlink_path("note") != 0) {
    return fail(21);
  }
  if (chdir_path("/") != 0) {
    return fail(22);
  }
  if (unlink_path("/tmp") != 0) {
    return fail(23);
  }

  const char dir_ok[] = "fs dir ok\n";
  if (write(1, dir_ok, sizeof(dir_ok) - 1) != (ssize_t)(sizeof(dir_ok) - 1)) {
    return fail(24);
  }
  return 0;
}
