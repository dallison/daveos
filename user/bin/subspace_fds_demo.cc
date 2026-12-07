/*
 * Pass file descriptors through a Subspace channel.
 *
 * The publisher writes its thread id, the descriptor count, and the
 * descriptor numbers into the slot. The subscriber duplicates them with
 * pidfd_open and pidfd_getfds, the same transfer SCM_RIGHTS does on a
 * UNIX socket.
 */
#include <unistd.h>

#include "client.h"

#include <cstring>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <vector>

extern "C" pid_t waitpid(pid_t pid, int* status, int options);
#ifndef WIFEXITED
#define WIFEXITED(status) (((status) & 0x7f) == 0)
#define WEXITSTATUS(status) (((status) & 0xff00) >> 8)
#endif

namespace {

constexpr const char* kChannel = "/fd_pass";
constexpr int64_t kSlotSize = 32;
constexpr int kNumSlots = 4;
constexpr char kTokens[][8] = {"alpha", "beta"};

void say(std::string_view s) {
  (void)write(STDOUT_FILENO, s.data(), s.size());
}

[[noreturn]] void die(int code, std::string_view msg) {
  say("subspace_fds_demo: ");
  say(msg);
  say("\n");
  _exit(code);
}

bool write_full(int fd, const void* p, size_t n) {
  const char* c = static_cast<const char*>(p);
  size_t off = 0;
  while (off < n) {
    ssize_t w = write(fd, c + off, n - off);
    if (w <= 0) {
      return false;
    }
    off += static_cast<size_t>(w);
  }
  return true;
}

bool read_full(int fd, void* p, size_t n) {
  char* c = static_cast<char*>(p);
  size_t off = 0;
  while (off < n) {
    ssize_t r = read(fd, c + off, n - off);
    if (r <= 0) {
      return false;
    }
    off += static_cast<size_t>(r);
  }
  return true;
}

void close_inherited_except(int keep_a, int keep_b) {
  for (int fd = 3; fd < 64; fd++) {
    if (fd != keep_a && fd != keep_b) {
      (void)close(fd);
    }
  }
}

bool read_token(int fd, const char* want) {
  char got[8]{};
  if (!read_full(fd, got, std::strlen(want))) {
    return false;
  }
  return std::strcmp(got, want) == 0;
}

int run_subscriber(int ready_fd, int ack_fd) {
  close_inherited_except(ready_fd, ack_fd);

  subspace::Client client;
  if (auto st = client.Init("fd-sub"); !st) {
    die(10, std::format("subscriber Init failed: {}", st.message()));
  }
  auto sub_or = client.CreateSubscriber(
      kChannel, subspace::SubscriberOptions().SetReliable(true));
  if (!sub_or) {
    die(11, std::format("CreateSubscriber failed: {}",
                        sub_or.status().message()));
  }
  subspace::Subscriber& sub = *sub_or;

  char ready = 'R';
  if (!write_full(ready_fd, &ready, 1)) {
    die(12, "ready write failed");
  }
  close(ready_fd);

  int tiny = 0;
  auto small = sub.ReadFds(std::span<int>(&tiny, 1));
  if (small) {
    die(13, "short buffer was accepted");
  }
  if (small.status().message() != "insufficient buffer for file descriptors") {
    die(14, std::format("short buffer error: {}", small.status().message()));
  }
  char saw_short = 'S';
  if (!write_full(ack_fd, &saw_short, 1)) {
    die(15, "short-buffer ack failed");
  }

  int got[4]{};
  auto n = sub.ReadFds(got);
  if (!n) {
    die(16, std::format("read_fds failed: {}", n.status().message()));
  }
  if (*n != 2 * sizeof(int)) {
    die(17, std::format("read_fds returned {} bytes", *n));
  }
  if (!read_token(got[0], kTokens[0]) || !read_token(got[1], kTokens[1])) {
    die(18, "received descriptor had the wrong bytes");
  }
  close(got[0]);
  close(got[1]);
  say("subspace_fds_demo: subscriber got both descriptors\n");

  char saw_ok = 'G';
  if (!write_full(ack_fd, &saw_ok, 1)) {
    die(19, "success ack failed");
  }
  close(ack_fd);
  return 0;
}

}  // namespace

int main() {
  say("subspace_fds_demo: begin\n");

  subspace::Client client;
  if (auto st = client.Init("fd-pub"); !st) {
    say(std::format("subspace_fds_demo: publisher Init failed: {}\n",
                    st.message()));
    return 1;
  }
  auto pub_or = client.CreatePublisher(
      kChannel, subspace::PublisherOptions()
                    .SetSlotSize(kSlotSize)
                    .SetNumSlots(kNumSlots)
                    .SetReliable(true)
                    .SetFixedSize(true));
  if (!pub_or) {
    say(std::format("subspace_fds_demo: CreatePublisher failed: {}\n",
                    pub_or.status().message()));
    return 2;
  }
  subspace::Publisher& pub = *pub_or;

  /* Two leading ints: sender tid, then the descriptor count. */
  const size_t max_fds = static_cast<size_t>(kSlotSize) / sizeof(int) - 2;
  std::vector<int> too_many(max_fds + 1, -1);
  auto overflow = pub.WriteFds(too_many);
  if (overflow) {
    say("subspace_fds_demo: oversized vector was accepted\n");
    return 3;
  }
  if (overflow.status().message() != "too many file descriptors for the slot") {
    say(std::format("subspace_fds_demo: overflow error: {}\n",
                    overflow.status().message()));
    return 4;
  }
  say("subspace_fds_demo: overflow rejected\n");

  int ready_pipe[2]{-1, -1};
  int ack_pipe[2]{-1, -1};
  if (pipe(ready_pipe) != 0 || pipe(ack_pipe) != 0) {
    say("subspace_fds_demo: pipe failed\n");
    return 5;
  }

  pid_t child = fork();
  if (child < 0) {
    say("subspace_fds_demo: fork failed\n");
    return 6;
  }
  if (child == 0) {
    close(ready_pipe[0]);
    close(ack_pipe[0]);
    _exit(run_subscriber(ready_pipe[1], ack_pipe[1]));
  }
  close(ready_pipe[1]);
  close(ack_pipe[1]);

  char ready = 0;
  if (!read_full(ready_pipe[0], &ready, 1) || ready != 'R') {
    say("subspace_fds_demo: subscriber did not become ready\n");
    return 7;
  }
  close(ready_pipe[0]);

  int data[2][2]{};
  for (int i = 0; i < 2; i++) {
    if (pipe(data[i]) != 0) {
      say("subspace_fds_demo: data pipe failed\n");
      return 8;
    }
    if (!write_full(data[i][1], kTokens[i], std::strlen(kTokens[i]))) {
      say("subspace_fds_demo: token write failed\n");
      return 9;
    }
  }

  std::vector<int> fds{data[0][0], data[1][0]};
  auto sent = pub.WriteFds(fds);
  if (!sent) {
    say(std::format("subspace_fds_demo: write_fds failed: {}\n",
                    sent.status().message()));
    return 10;
  }
  say("subspace_fds_demo: publisher sent descriptors\n");

  char ack = 0;
  if (!read_full(ack_pipe[0], &ack, 1) || ack != 'S') {
    say("subspace_fds_demo: expected short-buffer ack\n");
    return 11;
  }
  sent = pub.WriteFds(fds);
  if (!sent) {
    say(std::format("subspace_fds_demo: second write_fds failed: {}\n",
                    sent.status().message()));
    return 12;
  }

  ack = 0;
  if (!read_full(ack_pipe[0], &ack, 1) || ack != 'G') {
    say("subspace_fds_demo: expected success ack\n");
    return 13;
  }
  close(ack_pipe[0]);
  for (int i = 0; i < 2; i++) {
    close(data[i][0]);
    close(data[i][1]);
  }

  int status = 0;
  if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
      WEXITSTATUS(status) != 0) {
    say(std::format("subspace_fds_demo: subscriber exited {}\n", status));
    return 14;
  }
  say("subspace_fds_demo: ok\n");
  return 0;
}
