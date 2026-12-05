/*
 * /bin/clear — clear the screen and home the cursor (CSI H / CSI 2 J).
 */
#include <unistd.h>

#include <cstdio>

namespace {

bool write_all(int fd, const char* p, size_t n) {
  while (n > 0) {
    ssize_t w = ::write(fd, p, n);
    if (w < 0) {
      return false;
    }
    p += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  (void)argc;
  (void)argv;
  static const char seq[] = "\033[H\033[2J";
  if (!write_all(STDOUT_FILENO, seq, sizeof(seq) - 1)) {
    std::perror("clear");
    return 1;
  }
  return 0;
}
