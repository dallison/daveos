/*
 * One pipe write end, three read ends.
 *
 * pipe() is the publisher and the first reader. pipe_reader() adds another
 * read fd on that same pipe, with its own cursor. Each read() receives every
 * byte written after that reader existed. A dup of a read fd still shares
 * one cursor, so the extra readers have to be created before the writes.
 *
 * The second half publishes into a pipe_buf() slot and reads it back with
 * pipe_msg(). That pointer is the slot itself: the kernel keeps the
 * subspace message until the next pipe_msg() or read() on that fd.
 *
 * The third half is the same fan-out with O_NONBLOCK. An empty read or
 * pipe_msg returns EAGAIN, and a write into a full pipe does too.
 */
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <syscall.h>

namespace {

constexpr int kReaders = 3;
const char* kMsgs[] = {"alpha", "beta", "gamma"};
constexpr int kNmsgs = 3;

void say(const char* s) { (void)write(1, s, strlen(s)); }

bool zcopy() {
  int z[2];
  if (pipe(z) != 0) {
    say("pipe_fanout: zcopy pipe failed\n");
    return false;
  }
  int rd[kReaders];
  rd[0] = z[0];
  for (int i = 1; i < kReaders; i++) {
    rd[i] = pipe_reader(z[0]);
    if (rd[i] < 0) {
      say("pipe_fanout: zcopy pipe_reader failed\n");
      return false;
    }
  }

  const char* slots[kNmsgs];
  for (int i = 0; i < kNmsgs; i++) {
    size_t len = strlen(kMsgs[i]);
    unsigned long cap = 0;
    char* b = static_cast<char*>(pipe_buf(z[1], 0, &cap));
    if (b == nullptr || cap < len) {
      say("pipe_fanout: zcopy pipe_buf failed\n");
      return false;
    }
    memcpy(b, kMsgs[i], len);
    if (write(z[1], b, len) != static_cast<ssize_t>(len)) {
      say("pipe_fanout: zcopy write failed\n");
      return false;
    }
    slots[i] = b;
  }

  for (int r = 0; r < kReaders; r++) {
    for (int i = 0; i < kNmsgs; i++) {
      size_t len = strlen(kMsgs[i]);
      struct pipe_msg m {};
      long n = pipe_msg(rd[r], &m);
      if (n != static_cast<long>(len) || m.data != slots[i] || m.len != len ||
          memcmp(m.data, kMsgs[i], len) != 0) {
        char msg[] = "pipe_fanout: zcopy reader 0 mismatch\n";
        msg[sizeof("pipe_fanout: zcopy reader ") - 1] =
            static_cast<char>('0' + r);
        say(msg);
        return false;
      }
    }
  }

  for (int i = 0; i < kReaders; i++) {
    (void)close(rd[i]);
  }
  (void)close(z[1]);
  return true;
}

bool set_nonblock(int fd) {
  int fl = fcntl(fd, F_GETFL);
  if (fl < 0) {
    return false;
  }
  return fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
}

bool again_read(int fd) {
  char b = 0;
  errno = 0;
  return read(fd, &b, 1) == -1 && errno == EAGAIN;
}

bool again_msg(int fd) {
  struct pipe_msg m {};
  errno = 0;
  return pipe_msg(fd, &m) == -1 && errno == EAGAIN;
}

bool nonblock() {
  int nb[2];
  if (pipe(nb) != 0) {
    say("pipe_fanout: nonblock pipe failed\n");
    return false;
  }
  int rd[kReaders];
  rd[0] = nb[0];
  for (int i = 1; i < kReaders; i++) {
    rd[i] = pipe_reader(nb[0]);
    if (rd[i] < 0) {
      say("pipe_fanout: nonblock pipe_reader failed\n");
      return false;
    }
  }
  if (!set_nonblock(nb[1])) {
    say("pipe_fanout: nonblock fcntl failed\n");
    return false;
  }
  for (int r = 0; r < kReaders; r++) {
    if (!set_nonblock(rd[r]) || !again_read(rd[r]) || !again_msg(rd[r])) {
      say("pipe_fanout: nonblock empty read failed\n");
      return false;
    }
  }

  for (int i = 0; i < kNmsgs; i++) {
    size_t len = strlen(kMsgs[i]);
    if (write(nb[1], kMsgs[i], len) != static_cast<ssize_t>(len)) {
      say("pipe_fanout: nonblock write failed\n");
      return false;
    }
  }
  for (int r = 0; r < kReaders; r++) {
    for (int i = 0; i < kNmsgs; i++) {
      char buf[32];
      size_t len = strlen(kMsgs[i]);
      if (read(rd[r], buf, len) != static_cast<ssize_t>(len) ||
          memcmp(buf, kMsgs[i], len) != 0) {
        say("pipe_fanout: nonblock reader mismatch\n");
        return false;
      }
    }
    if (!again_read(rd[r]) || !again_msg(rd[r])) {
      say("pipe_fanout: nonblock drained read failed\n");
      return false;
    }
  }

  const char* slots[kNmsgs];
  for (int i = 0; i < kNmsgs; i++) {
    size_t len = strlen(kMsgs[i]);
    unsigned long cap = 0;
    char* b = static_cast<char*>(pipe_buf(nb[1], 0, &cap));
    if (b == nullptr || cap < len) {
      say("pipe_fanout: nonblock pipe_buf failed\n");
      return false;
    }
    memcpy(b, kMsgs[i], len);
    if (write(nb[1], b, len) != static_cast<ssize_t>(len)) {
      say("pipe_fanout: nonblock zcopy write failed\n");
      return false;
    }
    slots[i] = b;
  }
  for (int r = 0; r < kReaders; r++) {
    for (int i = 0; i < kNmsgs; i++) {
      size_t len = strlen(kMsgs[i]);
      struct pipe_msg m {};
      long n = pipe_msg(rd[r], &m);
      if (n != static_cast<long>(len) || m.data != slots[i] || m.len != len ||
          memcmp(m.data, kMsgs[i], len) != 0) {
        say("pipe_fanout: nonblock zcopy mismatch\n");
        return false;
      }
    }
    if (!again_msg(rd[r])) {
      say("pipe_fanout: nonblock zcopy drain failed\n");
      return false;
    }
  }

  if (fcntl(nb[1], F_SETPIPE_SZ, 4096) != 4096) {
    say("pipe_fanout: nonblock pipe size failed\n");
    return false;
  }
  char full[4096];
  memset(full, 'Q', sizeof(full));
  if (write(nb[1], full, sizeof(full)) != static_cast<ssize_t>(sizeof(full))) {
    say("pipe_fanout: nonblock fill failed\n");
    return false;
  }
  char extra = 'x';
  errno = 0;
  if (write(nb[1], &extra, 1) != -1 || errno != EAGAIN) {
    say("pipe_fanout: nonblock full write failed\n");
    return false;
  }
  for (int r = 0; r < kReaders; r++) {
    char got[4096];
    if (read(rd[r], got, sizeof(got)) != static_cast<ssize_t>(sizeof(got)) ||
        memcmp(got, full, sizeof(full)) != 0 || !again_read(rd[r])) {
      say("pipe_fanout: nonblock fill read failed\n");
      return false;
    }
  }

  for (int i = 0; i < kReaders; i++) {
    (void)close(rd[i]);
  }
  (void)close(nb[1]);
  return true;
}

bool unix_sockets() {
  int sv[2];
  char buf[8];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
    say("pipe_fanout: socketpair failed\n");
    return false;
  }
  if (write(sv[0], "sock", 4) != 4 || read(sv[1], buf, sizeof(buf)) != 4 ||
      memcmp(buf, "sock", 4) != 0) {
    say("pipe_fanout: socket stream failed\n");
    return false;
  }
  int extra = pipe_reader(sv[1]);
  unsigned long cap = 0;
  char* slot = static_cast<char*>(pipe_buf(sv[0], 0, &cap));
  if (extra < 0 || slot == nullptr || cap < 4) {
    say("pipe_fanout: socket fanout setup failed\n");
    return false;
  }
  memcpy(slot, "zero", 4);
  if (write(sv[0], slot, 4) != 4) {
    say("pipe_fanout: socket zcopy write failed\n");
    return false;
  }
  struct pipe_msg mine {};
  struct pipe_msg theirs {};
  if (pipe_msg(sv[1], &mine) != 4 || mine.data != slot || mine.len != 4 ||
      memcmp(mine.data, "zero", 4) != 0 || pipe_msg(extra, &theirs) != 4 ||
      theirs.data != slot || memcmp(theirs.data, "zero", 4) != 0) {
    say("pipe_fanout: socket zcopy failed\n");
    return false;
  }
  (void)close(extra);
  (void)close(sv[0]);
  (void)close(sv[1]);

  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
    return false;
  }
  pid_t kid = fork();
  if (kid < 0) {
    return false;
  }
  if (kid == 0) {
    (void)close(sv[0]);
    char b = 0;
    _exit(read(sv[1], &b, 1) == 0 ? 0 : 1);
  }
  (void)close(sv[0]);
  (void)close(sv[1]);
  int st = 0;
  if (waitpid(kid, &st, 0) != kid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
    say("pipe_fanout: socket close failed\n");
    return false;
  }

  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
    return false;
  }
  (void)close(sv[1]);
  errno = 0;
  if (write(sv[0], "x", 1) != -1 || errno != EPIPE) {
    say("pipe_fanout: socket epipe failed\n");
    return false;
  }
  (void)close(sv[0]);

  if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0 ||
      send(sv[0], "ab", 2, 0) != 2 || send(sv[0], "c", 1, 0) != 1 ||
      recv(sv[1], buf, sizeof(buf), 0) != 2 || memcmp(buf, "ab", 2) != 0 ||
      recv(sv[1], buf, sizeof(buf), 0) != 1 || buf[0] != 'c') {
    say("pipe_fanout: seqpacket failed\n");
    return false;
  }
  (void)close(sv[0]);
  if (recv(sv[1], buf, sizeof(buf), 0) != 0) {
    say("pipe_fanout: seqpacket eof failed\n");
    return false;
  }
  (void)close(sv[1]);

  if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0 ||
      send(sv[0], "ab", 2, 0) != 2 || send(sv[0], "c", 1, 0) != 1 ||
      recv(sv[1], buf, sizeof(buf), 0) != 2 || memcmp(buf, "ab", 2) != 0 ||
      recv(sv[1], buf, sizeof(buf), 0) != 1 || buf[0] != 'c') {
    say("pipe_fanout: dgram failed\n");
    return false;
  }
  (void)close(sv[1]);
  errno = 0;
  if (send(sv[0], "z", 1, 0) != -1 || errno != EPIPE) {
    say("pipe_fanout: dgram epipe failed\n");
    return false;
  }
  (void)close(sv[0]);

  int p[2];
  if (pipe(p) != 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
    say("pipe_fanout: scm setup failed\n");
    return false;
  }
  char cbuf[CMSG_SPACE(sizeof(int))];
  memset(cbuf, 0, sizeof(cbuf));
  const char payload[] = "Z";
  struct iovec iov {};
  iov.iov_base = const_cast<char*>(payload);
  iov.iov_len = 1;
  struct msghdr mh {};
  mh.msg_iov = &iov;
  mh.msg_iovlen = 1;
  mh.msg_control = cbuf;
  mh.msg_controllen = sizeof(cbuf);
  struct cmsghdr* cmsg = CMSG_FIRSTHDR(&mh);
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = SCM_RIGHTS;
  cmsg->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(cmsg), &p[1], sizeof(int));
  mh.msg_controllen = cmsg->cmsg_len;
  if (sendmsg(sv[0], &mh, 0) != 1) {
    say("pipe_fanout: sendmsg failed\n");
    return false;
  }
  char rbuf[4];
  struct iovec riov {};
  riov.iov_base = rbuf;
  riov.iov_len = sizeof(rbuf);
  char rcbuf[CMSG_SPACE(sizeof(int))];
  memset(rcbuf, 0, sizeof(rcbuf));
  struct msghdr rmh {};
  rmh.msg_iov = &riov;
  rmh.msg_iovlen = 1;
  rmh.msg_control = rcbuf;
  rmh.msg_controllen = sizeof(rcbuf);
  if (recvmsg(sv[1], &rmh, 0) != 1 || rbuf[0] != 'Z') {
    say("pipe_fanout: recvmsg data failed\n");
    return false;
  }
  cmsg = CMSG_FIRSTHDR(&rmh);
  int got = -1;
  if (cmsg == nullptr || cmsg->cmsg_type != SCM_RIGHTS ||
      cmsg->cmsg_len < CMSG_LEN(sizeof(int))) {
    say("pipe_fanout: recvmsg rights failed\n");
    return false;
  }
  memcpy(&got, CMSG_DATA(cmsg), sizeof(got));
  if (write(got, "Q", 1) != 1) {
    say("pipe_fanout: passed fd write failed\n");
    return false;
  }
  char qb = 0;
  if (read(p[0], &qb, 1) != 1 || qb != 'Q') {
    say("pipe_fanout: passed fd read failed\n");
    return false;
  }
  (void)close(got);
  (void)close(p[0]);
  (void)close(p[1]);
  (void)close(sv[0]);
  (void)close(sv[1]);
  return true;
}

}  // namespace

int main() {
  int data[2];
  if (pipe(data) != 0) {
    say("pipe_fanout: pipe failed\n");
    return 1;
  }
  int rd[kReaders];
  rd[0] = data[0];
  for (int i = 1; i < kReaders; i++) {
    rd[i] = pipe_reader(data[0]);
    if (rd[i] < 0) {
      say("pipe_fanout: pipe_reader failed\n");
      return 1;
    }
  }

  for (int i = 0; i < kNmsgs; i++) {
    size_t len = strlen(kMsgs[i]);
    if (write(data[1], kMsgs[i], len) != static_cast<ssize_t>(len)) {
      say("pipe_fanout: write failed\n");
      return 1;
    }
  }

  for (int r = 0; r < kReaders; r++) {
    for (int i = 0; i < kNmsgs; i++) {
      char buf[32];
      size_t len = strlen(kMsgs[i]);
      if (read(rd[r], buf, len) != static_cast<ssize_t>(len) ||
          memcmp(buf, kMsgs[i], len) != 0) {
        char msg[] = "pipe_fanout: reader ? mismatch\n";
        msg[sizeof(msg) - 12] = static_cast<char>('0' + r);
        say(msg);
        return 1;
      }
    }
  }

  for (int i = 0; i < kReaders; i++) {
    (void)close(rd[i]);
  }
  (void)close(data[1]);
  if (!zcopy() || !nonblock()) {
    return 1;
  }
  if (!unix_sockets()) {
    return 1;
  }
  say("pipe_fanout: ok\n");
  return 0;
}
