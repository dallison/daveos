/*
 * memfd_create, seals, memfd_secret, and execveat(AT_EMPTY_PATH).
 * The re-exec'd child prints the success line.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static void cons(const char* msg) {
  int fd = open("/dev/console", O_WRONLY | O_CLOEXEC);
  if (fd < 0) {
    fd = 1;
  }
  (void)write(fd, msg, strlen(msg));
  if (fd != 1) {
    close(fd);
  }
}

static int fail(int code) {
  char buf[32];
  snprintf(buf, sizeof(buf), "memfd_demo fail %d\n", code);
  cons(buf);
  return 1;
}

static int copy_self(int dst) {
  int src = open("/bin/demo/memfd_demo", O_RDONLY | O_CLOEXEC);
  if (src < 0) {
    return -1;
  }
  char buf[4096];
  for (;;) {
    ssize_t n = read(src, buf, sizeof(buf));
    if (n < 0) {
      close(src);
      return -1;
    }
    if (n == 0) {
      break;
    }
    ssize_t off = 0;
    while (off < n) {
      ssize_t w = write(dst, buf + off, (size_t)(n - off));
      if (w < 0) {
        close(src);
        return -1;
      }
      off += w;
    }
  }
  close(src);
  return 0;
}

int main(int argc, char** argv) {
  if (argc >= 2 && strcmp(argv[1], "exec-child") == 0) {
    cons("memfd_demo ok\n");
    return 0;
  }

  if (memfd_create("a/b", MFD_CLOEXEC) >= 0 || errno != EINVAL) {
    return fail(1);
  }

  int fd = memfd_create("demo", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  if (fd < 0) {
    return fail(2);
  }
  int fl = fcntl(fd, F_GETFD);
  if ((fl & FD_CLOEXEC) == 0) {
    return fail(3);
  }
  if (ftruncate(fd, 4096) != 0) {
    return fail(4);
  }
  if (write(fd, "hello", 5) != 5) {
    return fail(5);
  }
  void* p = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED) {
    return fail(6);
  }
  if (memcmp(p, "hello", 5) != 0) {
    return fail(7);
  }
  memcpy(p, "world", 5);
  if (munmap(p, 4096) != 0) {
    return fail(8);
  }
  if (lseek(fd, 0, SEEK_SET) != 0) {
    return fail(9);
  }
  char got[8];
  if (read(fd, got, 5) != 5 || memcmp(got, "world", 5) != 0) {
    return fail(10);
  }

  char link[64];
  char path[32];
  snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
  ssize_t ln = readlink(path, link, sizeof(link) - 1);
  if (ln < 0) {
    return fail(11);
  }
  link[ln] = '\0';
  if (strcmp(link, "memfd:demo (deleted)") != 0) {
    return fail(12);
  }

  unsigned seals = (unsigned)fcntl(fd, F_ADD_SEALS,
                                   F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE);
  if (seals != 0) {
    return fail(13);
  }
  if (ftruncate(fd, 0) == 0 || errno != EPERM) {
    return fail(14);
  }
  if (ftruncate(fd, 8192) == 0 || errno != EPERM) {
    return fail(15);
  }
  if (lseek(fd, 0, SEEK_SET) != 0 || write(fd, "x", 1) == 1 || errno != EPERM) {
    return fail(16);
  }
  void* rw = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (rw != MAP_FAILED || errno != EPERM) {
    return fail(17);
  }
  void* ro = mmap(0, 4096, PROT_READ, MAP_SHARED, fd, 0);
  if (ro == MAP_FAILED || memcmp(ro, "world", 5) != 0) {
    return fail(18);
  }
  if (mprotect(ro, 4096, PROT_READ | PROT_WRITE) == 0 || errno != EPERM) {
    return fail(19);
  }
  if (munmap(ro, 4096) != 0) {
    return fail(20);
  }
  int held = fcntl(fd, F_GET_SEALS);
  if (held != (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE)) {
    return fail(21);
  }
  close(fd);

  int locked = memfd_create("locked", 0);
  if (locked < 0 || fcntl(locked, F_GET_SEALS) != F_SEAL_SEAL) {
    return fail(22);
  }
  if (fcntl(locked, F_ADD_SEALS, F_SEAL_SHRINK) == 0 || errno != EPERM) {
    return fail(23);
  }
  close(locked);

  int nox = memfd_create("nox", MFD_CLOEXEC | MFD_NOEXEC_SEAL);
  if (nox < 0) {
    return fail(24);
  }
  char* nav[] = {"nox", 0};
  if (execveat(nox, "", nav, nav, AT_EMPTY_PATH) == 0 || errno != EACCES) {
    return fail(25);
  }
  close(nox);

  int sec = memfd_secret(MFD_CLOEXEC);
  if (sec < 0) {
    return fail(26);
  }
  if (write(sec, "no", 2) >= 0 || errno != EINVAL) {
    return fail(27);
  }
  if (ftruncate(sec, 4096) != 0) {
    return fail(28);
  }
  unsigned char* s =
      mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, sec, 0);
  if (s == MAP_FAILED) {
    return fail(29);
  }
  s[0] = 0xa5;
  s[1] = 0x5a;
  if (s[0] != 0xa5 || s[1] != 0x5a) {
    return fail(30);
  }
  if (mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, sec, 0) != MAP_FAILED ||
      errno != EINVAL) {
    return fail(31);
  }
  int plain = memfd_create("plain", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  if (plain < 0 || ftruncate(plain, 64) != 0) {
    return fail(32);
  }
  if (write(plain, s, 2) >= 0 || errno != EFAULT) {
    return fail(33);
  }
  if (munmap(s, 4096) != 0) {
    return fail(34);
  }
  char secret_link[64];
  snprintf(path, sizeof(path), "/proc/self/fd/%d", sec);
  ln = readlink(path, secret_link, sizeof(secret_link) - 1);
  if (ln < 0) {
    return fail(35);
  }
  secret_link[ln] = '\0';
  if (strcmp(secret_link, "anon_inode:[secretmem]") != 0) {
    return fail(36);
  }
  close(sec);
  close(plain);

  int ex = memfd_create("exec", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  if (ex < 0 || copy_self(ex) != 0) {
    return fail(37);
  }
  if (lseek(ex, 0, SEEK_SET) != 0) {
    return fail(38);
  }
  char* eargv[] = {"memfd_demo", "exec-child", 0};
  execveat(ex, "", eargv, eargv, AT_EMPTY_PATH);
  return fail(39);
}
