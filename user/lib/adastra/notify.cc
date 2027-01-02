#include "adastra_notify.h"

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

int adastra_notify_fd(void) {
  const char* p = getenv(ADASTRA_NOTIFY_ENV);
  if (!p) return -1;
  int fd = 0;
  for (; *p; ++p) {
    if (*p < '0' || *p > '9') return -1;
    const int digit = *p - '0';
    if (fd > (INT_MAX - digit) / 10) return -1;
    fd = fd * 10 + digit;
  }
  return fd > STDERR_FILENO ? fd : -1;
}

namespace {

void send_ready(int fd) {
  // StageZero may have timed out. Block SIGPIPE just for this write, without
  // changing the daemon's signal handlers or consuming a pending signal.
  sigset_t pipe, old, pending;
  sigemptyset(&pipe);
  sigaddset(&pipe, SIGPIPE);
  if (sigprocmask(SIG_BLOCK, &pipe, &old) < 0) return;
  const bool drain = sigpending(&pending) == 0 && !sigismember(&pending, SIGPIPE);
  const int64_t ready = 1;  // One atomic pipe write, as read by StageZero.
  ssize_t n;
  do {
    n = write(fd, &ready, sizeof(ready));
  } while (n < 0 && errno == EINTR);
  if (n < 0 && errno == EPIPE && drain) {
    const timespec zero{};
    while (sigtimedwait(&pipe, nullptr, &zero) < 0 && errno == EINTR) {}
  }
  sigprocmask(SIG_SETMASK, &old, nullptr);
}

void consume(bool ready) {
  const int saved = errno;
  const int fd = adastra_notify_fd();
  if (getenv(ADASTRA_NOTIFY_ENV)) unsetenv(ADASTRA_NOTIFY_ENV);
  if (fd >= 0) {
    if (ready) send_ready(fd);
    close(fd);
  }
  errno = saved;
}

}  // namespace

void adastra_notify_ready(void) { consume(true); }
void adastra_notify_discard(void) { consume(false); }
