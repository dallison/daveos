/*
 * Unix socket fan-out on subspace channels.
 *
 * socketpair is the publisher and the first reader. pipe_reader() adds
 * another read fd on the inbound channel, with its own cursor. Each of
 * those fds receives every later write. dup and fork still share one
 * cursor, so the extra readers are created before the writes.
 *
 * The copy half uses read() on every receiver. A stream read of the
 * message length returns that write. A datagram or seqpacket read into a
 * larger buffer still returns one message.
 *
 * The zero-copy half fills a pipe_buf() slot and write()s that pointer.
 * pipe_msg() on each receiver returns the same slot address.
 *
 * SCM_RIGHTS is sent on all three types. The extra receivers read() the
 * payload. The original socket recvmsg()s the payload and the passed fd.
 */
#include <cstdio>
#include <cstring>
#include <sys/socket.h>
#include <unistd.h>

#include <syscall.h>

namespace {

constexpr int kReaders = 3;
const char* kMsgs[] = {"alpha", "beta", "gamma"};
constexpr int kNmsgs = 3;

void say(const char* s) { (void)write(1, s, strlen(s)); }

const char* type_name(int type) {
  if (type == SOCK_STREAM) {
    return "stream";
  }
  if (type == SOCK_DGRAM) {
    return "dgram";
  }
  return "seqpacket";
}

bool fail(int type, const char* what) {
  char line[96];
  std::snprintf(line, sizeof(line), "unix_fanout: %s %s\n", type_name(type),
                what);
  say(line);
  return false;
}

bool open_readers(int type, int sv[2], int rd[kReaders]) {
  if (socketpair(AF_UNIX, type, 0, sv) != 0) {
    return fail(type, "socketpair failed");
  }
  rd[0] = sv[1];
  for (int i = 1; i < kReaders; i++) {
    rd[i] = pipe_reader(sv[1]);
    if (rd[i] < 0) {
      return fail(type, "pipe_reader failed");
    }
  }
  return true;
}

void close_readers(int sv[2], int rd[kReaders]) {
  for (int i = 1; i < kReaders; i++) {
    if (rd[i] >= 0) {
      (void)close(rd[i]);
    }
  }
  if (sv[0] >= 0) {
    (void)close(sv[0]);
  }
  if (sv[1] >= 0) {
    (void)close(sv[1]);
  }
}

/* Every receiver read()s each write. Packet sockets do not concatenate. */
bool copy_fanout(int type) {
  int sv[2] = {-1, -1};
  int rd[kReaders];
  for (int i = 0; i < kReaders; i++) {
    rd[i] = -1;
  }
  if (!open_readers(type, sv, rd)) {
    close_readers(sv, rd);
    return false;
  }
  for (int i = 0; i < kNmsgs; i++) {
    size_t len = strlen(kMsgs[i]);
    if (write(sv[0], kMsgs[i], len) != static_cast<ssize_t>(len)) {
      close_readers(sv, rd);
      return fail(type, "copy write failed");
    }
  }
  for (int r = 0; r < kReaders; r++) {
    for (int i = 0; i < kNmsgs; i++) {
      char buf[32];
      size_t len = strlen(kMsgs[i]);
      /* A stream read stops at the requested length. A larger read on a
       * datagram or seqpacket still returns one message. */
      size_t ask = type == SOCK_STREAM ? len : sizeof(buf);
      memset(buf, 0, sizeof(buf));
      if (read(rd[r], buf, ask) != static_cast<ssize_t>(len) ||
          memcmp(buf, kMsgs[i], len) != 0) {
        close_readers(sv, rd);
        return fail(type, "copy read mismatch");
      }
    }
  }
  close_readers(sv, rd);
  return true;
}

/* Publisher fills the slot. Each receiver sees that same address. */
bool zcopy_fanout(int type) {
  int sv[2] = {-1, -1};
  int rd[kReaders];
  for (int i = 0; i < kReaders; i++) {
    rd[i] = -1;
  }
  if (!open_readers(type, sv, rd)) {
    close_readers(sv, rd);
    return false;
  }
  const char* slots[kNmsgs];
  for (int i = 0; i < kNmsgs; i++) {
    size_t len = strlen(kMsgs[i]);
    unsigned long cap = 0;
    char* b = static_cast<char*>(pipe_buf(sv[0], 0, &cap));
    if (b == nullptr || cap < len) {
      close_readers(sv, rd);
      return fail(type, "pipe_buf failed");
    }
    memcpy(b, kMsgs[i], len);
    if (write(sv[0], b, len) != static_cast<ssize_t>(len)) {
      close_readers(sv, rd);
      return fail(type, "zcopy write failed");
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
        close_readers(sv, rd);
        return fail(type, "zcopy mismatch");
      }
    }
  }
  close_readers(sv, rd);
  return true;
}

/* Extra readers use read(). The original socket receives the passed fd. */
bool scm_rights(int type) {
  int p[2] = {-1, -1};
  int sv[2] = {-1, -1};
  int rd[kReaders];
  for (int i = 0; i < kReaders; i++) {
    rd[i] = -1;
  }
  if (pipe(p) != 0) {
    return fail(type, "scm pipe failed");
  }
  if (!open_readers(type, sv, rd)) {
    (void)close(p[0]);
    (void)close(p[1]);
    close_readers(sv, rd);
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
    (void)close(p[0]);
    (void)close(p[1]);
    close_readers(sv, rd);
    return fail(type, "sendmsg failed");
  }
  for (int r = 1; r < kReaders; r++) {
    char buf[8];
    memset(buf, 0, sizeof(buf));
    if (read(rd[r], buf, sizeof(buf)) != 1 || buf[0] != 'Z') {
      (void)close(p[0]);
      (void)close(p[1]);
      close_readers(sv, rd);
      return fail(type, "scm read failed");
    }
  }
  char rbuf[8];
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
    (void)close(p[0]);
    (void)close(p[1]);
    close_readers(sv, rd);
    return fail(type, "recvmsg data failed");
  }
  cmsg = CMSG_FIRSTHDR(&rmh);
  int got = -1;
  if (cmsg == nullptr || cmsg->cmsg_type != SCM_RIGHTS ||
      cmsg->cmsg_len < CMSG_LEN(sizeof(int))) {
    (void)close(p[0]);
    (void)close(p[1]);
    close_readers(sv, rd);
    return fail(type, "recvmsg rights failed");
  }
  memcpy(&got, CMSG_DATA(cmsg), sizeof(got));
  if (write(got, "Q", 1) != 1) {
    (void)close(got);
    (void)close(p[0]);
    (void)close(p[1]);
    close_readers(sv, rd);
    return fail(type, "passed fd write failed");
  }
  char qb = 0;
  if (read(p[0], &qb, 1) != 1 || qb != 'Q') {
    (void)close(got);
    (void)close(p[0]);
    (void)close(p[1]);
    close_readers(sv, rd);
    return fail(type, "passed fd read failed");
  }
  (void)close(got);
  (void)close(p[0]);
  (void)close(p[1]);
  close_readers(sv, rd);
  return true;
}

bool one_type(int type) {
  return copy_fanout(type) && zcopy_fanout(type) && scm_rights(type);
}

}  // namespace

int main() {
  if (!one_type(SOCK_STREAM) || !one_type(SOCK_SEQPACKET) ||
      !one_type(SOCK_DGRAM)) {
    return 1;
  }
  say("unix_fanout: ok\n");
  return 0;
}
