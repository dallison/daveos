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
  say("pipe_fanout: ok\n");
  return 0;
}
