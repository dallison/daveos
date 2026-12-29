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
#include "subspace.h"

#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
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

/* An fd holder can add a reader. Knowing the same channel's name must not
 * grant access to its buffers or let a public client change its endpoints. */
bool private_socket_channel() {
  int sv[2] = {-1, -1};
  int rd[kReaders] = {-1, -1, -1};
  if (!open_readers(SOCK_STREAM, sv, rd)) {
    close_readers(sv, rd);
    return false;
  }
  char name[64];
  SubspaceClient client{};
  if (syscall(DAVEOS_SYS_PIPE_CHAN, rd[1], name, sizeof(name)) < 0 ||
      !subspace_client_init(&client, "unix_fanout")) {
    close_readers(sv, rd);
    return fail(SOCK_STREAM, "channel setup failed");
  }
  SubspacePublisher pub{};
  SubspaceSubscriber sub{};
  char error[SUBSPACE_MAX_ERROR]{};
  int pubs = 0;
  int subs = 0;
  bool ok = subspace_channel_info(&client, name, &pubs, &subs, error) &&
            pubs == 1 && subs == kReaders &&
            !subspace_create_publisher(&client, name, 64, 4096, true, &pub) &&
            !subspace_create_subscriber(&client, name, true, &sub) &&
            !subspace_get_triggers(&client, name, &pub, error) &&
            !subspace_resize_channel(&client, name, 8192, &pub, error) &&
            !subspace_remove_publisher(&client, name, 0, error) &&
            !subspace_remove_subscriber(&client, name, 0, error);
  if (ok) {
    std::snprintf(pub.channel_name, sizeof(pub.channel_name), "%s", name);
    ok = !subspace_publisher_refresh_buffers(&client, &pub) &&
         write(sv[0], "P", 1) == 1;
  }
  for (int i = 0; ok && i < kReaders; i++) {
    char byte = 0;
    ok = read(rd[i], &byte, 1) == 1 && byte == 'P';
  }
  close_readers(sv, rd);
  /* Once the socket dies the same name is available for normal pub/sub. */
  if (ok) {
    ok = subspace_create_publisher(&client, name, 8, 256, false, &pub) &&
         subspace_create_subscriber(&client, name, false, &sub) &&
         subspace_remove_subscriber(&client, name, sub.subscriber_id, error) &&
         subspace_remove_publisher(&client, name, pub.publisher_id, error);
    subspace_subscriber_close(&sub);
    subspace_publisher_close(&pub);
  }
  (void)subspace_client_close(&client);
  return ok || fail(SOCK_STREAM, "channel isolation failed");
}

bool read_file(const char* path, char* buf, size_t cap) {
  int fd = open(path, O_RDONLY);
  if (fd < 0 || cap == 0) {
    if (fd >= 0) {
      (void)close(fd);
    }
    return false;
  }
  size_t n = 0;
  while (n + 1 < cap) {
    long r = read(fd, buf + n, cap - 1 - n);
    if (r < 0) {
      (void)close(fd);
      return false;
    }
    if (r == 0) {
      break;
    }
    n += static_cast<size_t>(r);
  }
  buf[n] = '\0';
  (void)close(fd);
  return true;
}

bool write_sysctl(const char* path, const char* text) {
  int fd = open(path, O_WRONLY);
  if (fd < 0) {
    return false;
  }
  size_t n = strlen(text);
  bool ok = write(fd, text, n) == static_cast<long>(n);
  (void)close(fd);
  return ok;
}

bool file_has(const char* path, const char* needle) {
  char buf[512];
  if (!read_file(path, buf, sizeof(buf))) {
    return false;
  }
  return strstr(buf, needle) != nullptr;
}

void say_file(const char* path) {
  char buf[512];
  if (!read_file(path, buf, sizeof(buf))) {
    say("unix_fanout: proc file unreadable\n");
    return;
  }
  say(buf);
  if (buf[0] != '\0' && buf[strlen(buf) - 1] != '\n') {
    say("\n");
  }
}

void proc_channel_name(const char* in, char* out, size_t cap) {
  size_t n = 0;
  if (in == nullptr || out == nullptr || cap == 0) {
    if (out != nullptr && cap > 0) {
      out[0] = '\0';
    }
    return;
  }
  while (*in == '/') {
    in++;
  }
  for (; *in != '\0' && n + 1 < cap; in++) {
    out[n++] = *in == '/' ? '.' : *in;
  }
  out[n] = '\0';
}

struct PipeGeomArg {
  int num_slots;
  int slot_size;
};

bool geom_of(int fd, int* slots, int* slot_size) {
  PipeGeomArg g{};
  if (syscall(DAVEOS_SYS_PIPE_GEOMETRY, fd, &g, 0) != 0) {
    return false;
  }
  *slots = g.num_slots;
  *slot_size = g.slot_size;
  return true;
}

bool geom_set(int fd, int slots, int slot_size) {
  PipeGeomArg g{};
  g.num_slots = slots;
  g.slot_size = slot_size;
  if (syscall(DAVEOS_SYS_PIPE_GEOMETRY, fd, &g, 1) != 0) {
    return false;
  }
  return g.num_slots == slots && g.slot_size == slot_size;
}

bool list_subspace(char names[][96], int cap, int* nout) {
  DIR* dir = opendir("/proc/subspace");
  if (dir == nullptr) {
    return false;
  }
  int n = 0;
  for (;;) {
    struct dirent* dent = readdir(dir);
    if (dent == nullptr) {
      break;
    }
    if (dent->d_name[0] == '.') {
      continue;
    }
    if (n >= cap) {
      (void)closedir(dir);
      return false;
    }
    snprintf(names[n], 96, "%s", dent->d_name);
    n++;
  }
  (void)closedir(dir);
  *nout = n;
  return true;
}

bool name_in(char names[][96], int n, const char* want) {
  for (int i = 0; i < n; i++) {
    if (strcmp(names[i], want) == 0) {
      return true;
    }
  }
  return false;
}

bool pipe_geometry_case() {
  int fds[2] = {-1, -1};
  int extra = -1;
  if (pipe(fds) != 0) {
    say("unix_fanout: geometry pipe failed\n");
    return false;
  }
  int slots = 0;
  int slot_size = 0;
  if (!geom_of(fds[0], &slots, &slot_size) || slots != 16 || slot_size != 2048) {
    (void)close(fds[0]);
    (void)close(fds[1]);
    say("unix_fanout: geometry new pipe ignored sysctl\n");
    return false;
  }
  extra = pipe_reader(fds[0]);
  if (extra < 0 || !geom_set(fds[1], 8, 1024)) {
    if (extra >= 0) {
      (void)close(extra);
    }
    (void)close(fds[0]);
    (void)close(fds[1]);
    say("unix_fanout: geometry reshape failed\n");
    return false;
  }
  char raw[96];
  char shown[96];
  long cn = syscall(DAVEOS_SYS_PIPE_CHAN, fds[0], raw, sizeof(raw));
  if (cn < 0) {
    (void)close(extra);
    (void)close(fds[0]);
    (void)close(fds[1]);
    say("unix_fanout: geometry channel name failed\n");
    return false;
  }
  proc_channel_name(raw, shown, sizeof(shown));
  char path[128];
  snprintf(path, sizeof(path), "/proc/subspace/%s", shown);
  if (write(fds[1], "G", 1) != 1) {
    (void)close(extra);
    (void)close(fds[0]);
    (void)close(fds[1]);
    say("unix_fanout: geometry write failed\n");
    return false;
  }
  /* A short stream write stays in the slot. Geometry is visible immediately.
   * The write becomes a published message when a reader flushes the slot. */
  if (!file_has(path, "name: /pipe/") || !file_has(path, "slots: 8\n") ||
      !file_has(path, "slot_size: 1024\n") ||
      !file_has(path, "subscribers: 2\n") || !file_has(path, "reliable: 1\n")) {
    say("unix_fanout: geometry proc mismatch\n");
    say_file(path);
    (void)close(extra);
    (void)close(fds[0]);
    (void)close(fds[1]);
    return false;
  }
  char a = 0;
  char b = 0;
  bool ok = read(fds[0], &a, 1) == 1 && a == 'G' && read(extra, &b, 1) == 1 &&
            b == 'G';
  /* Reliable activation is the first published message; the flushed "G"
   * is the second. Activation is omitted from the byte count. */
  bool published = ok && file_has(path, "messages: 2\n") &&
                   file_has(path, "bytes: 1\n");
  if (ok && !published) {
    say("unix_fanout: geometry message not published\n");
    say_file(path);
  }
  (void)close(extra);
  (void)close(fds[0]);
  (void)close(fds[1]);
  if (!ok) {
    say("unix_fanout: geometry fanout read failed\n");
  }
  return published;
}

bool socket_geometry_case() {
  char before[64][96];
  int nbefore = 0;
  if (!list_subspace(before, 64, &nbefore)) {
    say("unix_fanout: geometry readdir failed\n");
    return false;
  }
  int sv[2] = {-1, -1};
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
    say("unix_fanout: geometry socketpair failed\n");
    return false;
  }
  char after[64][96];
  int nafter = 0;
  if (!list_subspace(after, 64, &nafter)) {
    (void)close(sv[0]);
    (void)close(sv[1]);
    say("unix_fanout: geometry readdir failed\n");
    return false;
  }
  const char* neu[4] = {};
  int nneu = 0;
  for (int i = 0; i < nafter; i++) {
    if (!name_in(before, nbefore, after[i])) {
      if (nneu < 4) {
        neu[nneu++] = after[i];
      }
    }
  }
  if (nneu != 2 || !geom_set(sv[0], 4, 512)) {
    (void)close(sv[0]);
    (void)close(sv[1]);
    say("unix_fanout: geometry socket reshape failed\n");
    return false;
  }
  int slots = 0;
  int slot_size = 0;
  bool shown = geom_of(sv[1], &slots, &slot_size) && slots == 4 &&
               slot_size == 512;
  for (int i = 0; i < nneu && shown; i++) {
    char path[128];
    snprintf(path, sizeof(path), "/proc/subspace/%s", neu[i]);
    shown = file_has(path, "slots: 4\n") && file_has(path, "slot_size: 512\n");
  }
  bool io = shown && write(sv[0], "S", 1) == 1;
  char b = 0;
  io = io && read(sv[1], &b, 1) == 1 && b == 'S';
  (void)close(sv[0]);
  (void)close(sv[1]);
  if (!io) {
    say("unix_fanout: geometry socket proc mismatch\n");
  }
  return io;
}

bool geometry_demo() {
  const char* slots_path = "/proc/sys/kernel/subspace_slots";
  const char* size_path = "/proc/sys/kernel/subspace_slot_size";
  if (!file_has(slots_path, "64\n") || !file_has(size_path, "4096\n")) {
    say("unix_fanout: geometry default mismatch\n");
    return false;
  }
  if (!write_sysctl(slots_path, "16\n") || !write_sysctl(size_path, "2048\n")) {
    say("unix_fanout: geometry sysctl write failed\n");
    return false;
  }
  bool ok = pipe_geometry_case();
  if (!write_sysctl(slots_path, "64\n") || !write_sysctl(size_path, "4096\n")) {
    say("unix_fanout: geometry sysctl restore failed\n");
    return false;
  }
  if (!ok || !file_has(slots_path, "64\n") || !file_has(size_path, "4096\n")) {
    if (ok) {
      say("unix_fanout: geometry sysctl restore mismatch\n");
    }
    return false;
  }
  int fds[2] = {-1, -1};
  if (pipe(fds) != 0) {
    say("unix_fanout: geometry restore pipe failed\n");
    return false;
  }
  int slots = 0;
  int slot_size = 0;
  bool restored =
      geom_of(fds[0], &slots, &slot_size) && slots == 64 && slot_size == 4096;
  (void)close(fds[0]);
  (void)close(fds[1]);
  if (!restored) {
    say("unix_fanout: geometry restore pipe mismatch\n");
    return false;
  }
  return socket_geometry_case();
}

}  // namespace

int main() {
  if (!one_type(SOCK_STREAM) || !one_type(SOCK_SEQPACKET) ||
      !one_type(SOCK_DGRAM) || !private_socket_channel() || !geometry_demo()) {
    return 1;
  }
  say("unix_fanout: ok\n");
  return 0;
}
