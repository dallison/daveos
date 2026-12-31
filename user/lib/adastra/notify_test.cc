#include "adastra_notify.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
  fprintf(stderr, "notify: line %d: %s\n", __LINE__, #expr); return 1; \
} } while (0)

int main() {
  CHECK(!getenv(ADASTRA_NOTIFY_ENV));
  CHECK(adastra_notify_fd() == -1);
  adastra_notify_ready();
  CHECK(dup2(STDOUT_FILENO, 3) == 3);
  const char* bad[] = {"", "0", "1", "2", "-3", " 3", "3x", "4294967299"};
  for (auto value : bad) {
    CHECK(setenv(ADASTRA_NOTIFY_ENV, value, 1) == 0);
    CHECK(adastra_notify_fd() == -1);
    adastra_notify_ready();
    CHECK(!getenv(ADASTRA_NOTIFY_ENV));
    CHECK(fcntl(3, F_GETFD) >= 0);
  }

  enum class Mode { Ready, Discard, Timeout };
  const Mode modes[] = {Mode::Ready, Mode::Discard, Mode::Timeout};
  for (auto mode : modes) {
    int p[2];
    CHECK(pipe(p) == 0);
    CHECK(dup2(p[1], 3) == 3);
    close(p[1]);
    CHECK(setenv(ADASTRA_NOTIFY_ENV, "3", 1) == 0);
    CHECK(adastra_notify_fd() == 3);
    if (mode == Mode::Timeout) {
      signal(SIGPIPE, SIG_DFL);
      close(p[0]);  // Late write after a timeout.
    }
    errno = EBUSY;
    if (mode == Mode::Discard) adastra_notify_discard();
    else adastra_notify_ready();
    CHECK(errno == EBUSY);
    CHECK(!getenv(ADASTRA_NOTIFY_ENV));
    CHECK(fcntl(3, F_GETFD) == -1 && errno == EBADF);
    CHECK(dup2(STDOUT_FILENO, 3) == 3);
    adastra_notify_ready();
    CHECK(fcntl(3, F_GETFD) >= 0);
    if (mode == Mode::Timeout) {
      CHECK(signal(SIGPIPE, SIG_IGN) == SIG_DFL);
      continue;
    }
    int64_t word;
    if (mode == Mode::Ready) {
      CHECK(read(p[0], &word, sizeof(word)) == sizeof(word) && word == 1);
    }
    CHECK(read(p[0], &word, sizeof(word)) == 0);
    close(p[0]);
  }
  return 0;
}
