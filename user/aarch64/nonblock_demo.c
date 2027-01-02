/*
 * O_NONBLOCK / SOCK_NONBLOCK (TODO 111): would-block I/O returns EAGAIN
 * instead of sleeping. Also exercise a timed-out Unix accept before
 * connecting to the same listener with a nonblocking socket.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define DEMO_FIONBIO 0x5421

static int fail(int code) {
  printf("nonblock FAIL %d\n", code);
  _exit(code);
  return code;
}

static int peer_is(int fd, pid_t pid, uid_t uid, gid_t gid) {
  struct ucred cred;
  socklen_t len = sizeof(cred);
  return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 &&
         len == sizeof(cred) && cred.pid == (uint32_t)pid &&
         cred.uid == uid && cred.gid == gid;
}

/* A completed connect must survive the client's exit before accept. The
 * listener and client deliberately change effective IDs after each snapshot. */
static void unix_connect_test(void) {
  struct sockaddr_un addr = {0};
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path + 1, "nb-peer", 7);
  socklen_t len = sizeof(sa_family_t) + 8;
  struct sockaddr* sa = (struct sockaddr*)&addr;
  int listener = socket(AF_UNIX, SOCK_STREAM, 0);
  int pair[2];
  pid_t parent = getpid();
  if (listener < 0 || bind(listener, sa, len) != 0 ||
      setegid(1101) != 0 || seteuid(1102) != 0 || listen(listener, 1) != 0 ||
      socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0 ||
      seteuid(0) != 0 || setegid(0) != 0) {
    fail(50);
  }
  if (!peer_is(pair[0], parent, 1102, 1101) ||
      !peer_is(pair[1], parent, 1102, 1101)) {
    fail(51);
  }
  close(pair[0]);
  close(pair[1]);

  /* A timed-out accept must leave no waiter to take the next connection. */
  struct timeval tv = {0, 10000};
  if (setsockopt(listener, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0 ||
      accept(listener, NULL, NULL) != -1 || errno != EAGAIN ||
      fcntl(listener, F_SETFL, O_NONBLOCK) != 0) {
    fail(52);
  }
  pid_t child = fork();
  if (child < 0) fail(53);
  if (child == 0) {
    close(listener);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0 || setegid(1201) != 0 || seteuid(1202) != 0 ||
        connect(fd, sa, len) != 0 || seteuid(0) != 0 || setegid(0) != 0 ||
        !peer_is(fd, parent, 1102, 1101)) {
      _exit(1);
    }
    struct pollfd p = {fd, POLLOUT, 0};
    int err = -1;
    socklen_t elen = sizeof(err);
    if (poll(&p, 1, 0) != 1 || p.revents != POLLOUT ||
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0 ||
        write(fd, "hello", 5) != 5) {
      _exit(2);
    }
    close(fd);
    _exit(0);
  }
  int status;
  if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
      WEXITSTATUS(status) != 0) {
    fail(54);
  }
  struct pollfd p = {listener, POLLIN, 0};
  int retry = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
  if (poll(&p, 1, 0) != 1 || p.revents != POLLIN || retry < 0 ||
      connect(retry, sa, len) != -1 || errno != EAGAIN) {
    fail(55);
  }
  int accepted = accept(listener, NULL, NULL);
  char data[5];
  if (accepted < 0 || !peer_is(accepted, child, 1202, 1201) ||
      poll(&p, 1, 0) != 0 || read(accepted, data, sizeof(data)) != 5 ||
      memcmp(data, "hello", 5) != 0 || read(accepted, data, 1) != 0) {
    fail(56);
  }
  close(accepted);
  if (connect(retry, sa, len) != 0 || close(listener) != 0) {
    fail(57);
  }
  p.fd = retry;
  if (poll(&p, 1, 0) != 1 || !(p.revents & POLLHUP) ||
      read(retry, data, 1) != 0) {
    fail(58);
  }
  close(retry);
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
  /* A free SCM_RIGHTS queue slot doesn't mean stream bytes will fit. */
  struct pollfd out = {sv[0], POLLOUT, 0};
  long bytes = 0;
  for (;;) {
    ssize_t n = write(sv[0], buf, sizeof(buf));
    if (n < 0) break;
    if (!n || (bytes += n) > 1024 * 1024) return fail(37);
  }
  if (errno != EAGAIN || !bytes || poll(&out, 1, 0) != 0 ||
      read(sv[1], buf, sizeof(buf)) <= 0 || poll(&out, 1, 0) != 1 ||
      out.revents != POLLOUT) {
    return fail(38);
  }
  while (read(sv[1], buf, sizeof(buf)) > 0) {
  }
  /* Reading must never make a writable socket block. One thread can poll
   * both ends, read one and then write the other. Short reads leave the
   * most messages queued for the fewest bytes. */
  int rounds = 0;
  for (; rounds < 4096 && poll(&out, 1, 0) == 1; rounds++) {
    if (rounds > 0 && read(sv[1], buf, 1) != 1) return fail(39);
    if (write(sv[0], "event", 5) != 5) return fail(43);
  }
  while (read(sv[1], buf, sizeof(buf)) > 0) {
  }
  if (rounds < 2 || poll(&out, 1, 0) != 1 || out.revents != POLLOUT) {
    return fail(44);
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

  unix_connect_test();
  printf("nonblock ok\n");
  return 0;
}
