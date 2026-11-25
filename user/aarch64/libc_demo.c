/*
 * C userland smoke test: libcdaveos write() plus writable ramfs create.
 */
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

static int fail(int code) {
  _exit(code);
  return code;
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

  const char done[] = "fs creat ok\n";
  if (write(1, done, sizeof(done) - 1) != (ssize_t)(sizeof(done) - 1)) {
    return fail(9);
  }
  return 0;
}
