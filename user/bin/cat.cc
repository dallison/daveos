/*
 * /bin/cat — copy files (or stdin) to stdout.
 *
 * Usage: cat [file...]
 */
#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

namespace {

int cat_fd(int fd) {
  char buf[4096];
  for (;;) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0) {
      return 1;
    }
    if (n == 0) {
      return 0;
    }
    ssize_t off = 0;
    while (off < n) {
      ssize_t w = write(1, buf + off, (size_t)(n - off));
      if (w <= 0) {
        return 1;
      }
      off += w;
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc <= 1) {
    return cat_fd(0) != 0 ? 1 : 0;
  }

  int status = 0;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "-") == 0) {
      if (cat_fd(0) != 0) {
        status = 1;
      }
      continue;
    }
    int fd = open(argv[i], O_RDONLY);
    if (fd < 0) {
      std::fprintf(stderr, "cat: cannot open %s\n", argv[i]);
      status = 1;
      continue;
    }
    if (cat_fd(fd) != 0) {
      status = 1;
    }
    close(fd);
  }
  return status;
}
