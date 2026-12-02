/*
 * O_NONBLOCK / SOCK_NONBLOCK (TODO 111): would-block I/O returns EAGAIN
 * instead of sleeping. Only calls that would block on a blocking fd are
 * avoided here; every blocking case uses a non-blocking descriptor.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define DEMO_FIONBIO 0x5421

static int fail(int code) {
  printf("nonblock FAIL %d\n", code);
  _exit(code);
  return code;
}

int main(void) {
  char buf[4096];
  memset(buf, 'x', sizeof(buf));

  /* Empty pipe, writer still open: read would block -> EAGAIN. */
  int p[2];
  if (pipe(p) != 0) {
    return fail(1);
  }
  if (fcntl(p[0], F_SETFL, O_NONBLOCK) != 0) {
    return fail(2);
  }
  if ((fcntl(p[0], F_GETFL) & O_NONBLOCK) == 0) {
    return fail(3);
  }
  errno = 0;
  if (read(p[0], buf, 1) != -1 || errno != EAGAIN) {
    return fail(4);
  }

  /* Fill the pipe through a non-blocking writer until it would block. */
  if (fcntl(p[1], F_SETFL, O_NONBLOCK) != 0) {
    return fail(5);
  }
  long written = 0;
  for (;;) {
    ssize_t n = write(p[1], buf, sizeof(buf));
    if (n < 0) {
      if (errno != EAGAIN) {
        return fail(6);
      }
      break;
    }
    if (n == 0) {
      return fail(7);
    }
    written += n;
    if (written > 1024L * 1024L) {
      return fail(8); /* pipe never filled */
    }
  }
  if (written == 0) {
    return fail(9);
  }

  /* Drain it; the read end then reports EAGAIN again. */
  long drained = 0;
  for (;;) {
    ssize_t n = read(p[0], buf, sizeof(buf));
    if (n < 0) {
      if (errno != EAGAIN) {
        return fail(10);
      }
      break;
    }
    if (n == 0) {
      return fail(11);
    }
    drained += n;
  }
  if (drained != written) {
    return fail(12);
  }

  /* FIONBIO clears O_NONBLOCK on the open file (shared with dup'd fds). */
  int off = 0;
  if (ioctl(p[0], DEMO_FIONBIO, &off) != 0) {
    return fail(13);
  }
  if ((fcntl(p[0], F_GETFL) & O_NONBLOCK) != 0) {
    return fail(14);
  }
  close(p[0]);
  close(p[1]);

  /* pipe2(O_NONBLOCK | O_CLOEXEC) through libc. */
  int q[2];
  if (pipe2(q, O_NONBLOCK | O_CLOEXEC) != 0) {
    return fail(20);
  }
  if ((fcntl(q[0], F_GETFD) & FD_CLOEXEC) == 0) {
    return fail(21);
  }
  errno = 0;
  if (read(q[0], buf, 1) != -1 || errno != EAGAIN) {
    return fail(22);
  }
  close(q[0]);
  close(q[1]);

  /* socketpair with SOCK_NONBLOCK | SOCK_CLOEXEC in the type argument. */
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                 sv) != 0) {
    return fail(30);
  }
  if ((fcntl(sv[0], F_GETFL) & O_NONBLOCK) == 0) {
    return fail(31);
  }
  if ((fcntl(sv[1], F_GETFD) & FD_CLOEXEC) == 0) {
    return fail(32);
  }
  errno = 0;
  if (recv(sv[0], buf, 1, 0) != -1 || errno != EAGAIN) {
    return fail(33);
  }
  if (send(sv[0], "hi", 2, 0) != 2) {
    return fail(34);
  }
  if (recv(sv[1], buf, sizeof(buf), 0) != 2) {
    return fail(35);
  }
  errno = 0;
  if (recv(sv[1], buf, 1, 0) != -1 || errno != EAGAIN) {
    return fail(36);
  }
  close(sv[0]);
  close(sv[1]);

  /* UDP socket created non-blocking; receive with nothing queued. */
  int us = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
  if (us < 0) {
    return fail(40);
  }
  if ((fcntl(us, F_GETFL) & O_NONBLOCK) == 0) {
    return fail(41);
  }
  errno = 0;
  if (recv(us, buf, 1, 0) != -1 || errno != EAGAIN) {
    return fail(42);
  }
  close(us);

  printf("nonblock ok\n");
  return 0;
}
