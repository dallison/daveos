/*
 * Multi-process Subspace demo (C++ client API).
 *
 * Parent process = unreliable publisher on /mp_unreliable.
 * Two forked children = unreliable subscribers.
 *
 * Parent creates the channel; children drop inherited FDs and join with
 * their own clients. For each of three messages the publisher waits until
 * both subscribers have acked receipt (avoids unreliable drop races).
 */
#include <unistd.h>

#include "client.h"

#include <chrono>
#include <cstring>
#include <format>
#include <string>
#include <string_view>

/* Avoid <sys/wait.h>: -Ikernel shadows libc <signal.h> (no siginfo_t). */
extern "C" pid_t waitpid(pid_t pid, int* status, int options);
#ifndef WIFEXITED
#define WIFEXITED(status) (((status) & 0x7f) == 0)
#define WEXITSTATUS(status) (((status) & 0xff00) >> 8)
#endif

namespace {

constexpr const char* kChannel = "/mp_unreliable";
constexpr int kNumMsgs = 3;
constexpr int kNumSlots = 8;
constexpr int64_t kSlotSize = 256;

void say(std::string_view s) {
  (void)write(STDOUT_FILENO, s.data(), s.size());
}

[[noreturn]] void die(int code, std::string_view msg) {
  say("subspace_mp_demo: ");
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

std::string msg_text(int i) { return std::format("mp-hello-{}", i); }

void close_inherited_except(int keep_a, int keep_b) {
  for (int fd = 3; fd < 64; fd++) {
    if (fd != keep_a && fd != keep_b) {
      (void)close(fd);
    }
  }
}

int run_subscriber(int id, int ready_fd, int ack_fd) {
  close_inherited_except(ready_fd, ack_fd);

  subspace::Client client;
  if (auto st = client.Init(std::format("mp-sub{}", id)); !st) {
    die(10, std::format("sub{} Init failed: {}", id, st.message()));
  }
  auto sub_or = client.CreateSubscriber(
      kChannel, subspace::SubscriberOptions().SetReliable(false));
  if (!sub_or) {
    die(11, std::format("sub{} CreateSubscriber failed: {}", id,
                        sub_or.status().message()));
  }
  subspace::Subscriber& sub = *sub_or;

  char ready = static_cast<char>('0' + id);
  if (!write_full(ready_fd, &ready, 1)) {
    die(12, "ready write failed");
  }
  close(ready_fd);

  for (int i = 0; i < kNumMsgs; i++) {
    auto msg_or = sub.ReadMessage();
    if (!msg_or) {
      die(13, std::format("sub{} ReadMessage failed: {}", id,
                          msg_or.status().message()));
    }
    if (msg_or->length == 0) {
      if (auto w = sub.Wait(std::chrono::seconds(5)); !w) {
        die(14, std::format("sub{} Wait failed: {}", id, w.message()));
      }
      msg_or = sub.ReadMessage();
      if (!msg_or) {
        die(15, std::format("sub{} ReadMessage failed: {}", id,
                            msg_or.status().message()));
      }
    }
    if (msg_or->length == 0 || msg_or->buffer == nullptr) {
      die(16, std::format("sub{} empty message", id));
    }
    const std::string want = msg_text(i);
    if (msg_or->length != want.size() ||
        std::memcmp(msg_or->buffer, want.data(), want.size()) != 0) {
      die(17, std::format("sub{} message mismatch want={} got_len={}", id,
                          want, msg_or->length));
    }
    say(std::format("subspace_mp_demo: sub{} got {}\n", id, want));
    /* Release before ack so the publisher can reuse the slot. */
    msg_or->Reset();
    char ack = static_cast<char>('A' + i);
    if (!write_full(ack_fd, &ack, 1)) {
      die(18, "ack write failed");
    }
  }
  close(ack_fd);
  say(std::format("subspace_mp_demo: sub{} ok\n", id));
  return 0;
}

}  // namespace

int main() {
  say("subspace_mp_demo: begin\n");

  subspace::Client pub_client;
  if (auto st = pub_client.Init("mp-pub"); !st) {
    say(std::format("subspace_mp_demo: publisher Init failed: {}\n",
                    st.message()));
    return 1;
  }
  auto pub_or = pub_client.CreatePublisher(
      kChannel, subspace::PublisherOptions()
                    .SetSlotSize(kSlotSize)
                    .SetNumSlots(kNumSlots)
                    .SetReliable(false));
  if (!pub_or) {
    say(std::format("subspace_mp_demo: CreatePublisher failed: {}\n",
                    pub_or.status().message()));
    return 2;
  }
  subspace::Publisher& pub = *pub_or;
  say("subspace_mp_demo: publisher ready\n");

  int ready_pipe[2]{-1, -1};
  int ack_pipe[2]{-1, -1};
  if (pipe(ready_pipe) != 0 || pipe(ack_pipe) != 0) {
    say("subspace_mp_demo: pipe failed\n");
    return 3;
  }

  pid_t kids[2]{-1, -1};
  for (int i = 0; i < 2; i++) {
    pid_t pid = fork();
    if (pid < 0) {
      say("subspace_mp_demo: fork failed\n");
      return 4;
    }
    if (pid == 0) {
      close(ready_pipe[0]);
      close(ack_pipe[0]);
      _exit(run_subscriber(i, ready_pipe[1], ack_pipe[1]));
    }
    kids[i] = pid;
  }
  close(ready_pipe[1]);
  close(ack_pipe[1]);

  char got[2]{};
  if (!read_full(ready_pipe[0], got, sizeof(got))) {
    say("subspace_mp_demo: ready read failed\n");
    return 5;
  }
  close(ready_pipe[0]);

  auto info_or = pub_client.GetChannelInfo(kChannel);
  if (!info_or || info_or->num_publishers < 1 ||
      info_or->num_subscribers < 2) {
    say(std::format(
        "subspace_mp_demo: expected 1 pub / 2 subs, got pubs={} subs={}\n",
        info_or ? info_or->num_publishers : -1,
        info_or ? info_or->num_subscribers : -1));
    return 6;
  }
  say(std::format("subspace_mp_demo: channel pubs={} subs={}\n",
                  info_or->num_publishers, info_or->num_subscribers));

  for (int i = 0; i < kNumMsgs; i++) {
    const std::string text = msg_text(i);
    auto buf_or = pub.GetMessageBuffer();
    if (!buf_or || *buf_or == nullptr) {
      say("subspace_mp_demo: GetMessageBuffer failed\n");
      return 7;
    }
    std::memcpy(*buf_or, text.data(), text.size());
    auto pubm = pub.PublishMessage(static_cast<int64_t>(text.size()));
    if (!pubm) {
      say(std::format("subspace_mp_demo: PublishMessage failed: {}\n",
                      pubm.status().message()));
      return 8;
    }
    say(std::format("subspace_mp_demo: pub sent {}\n", text));

    char acks[2]{};
    if (!read_full(ack_pipe[0], acks, sizeof(acks))) {
      say("subspace_mp_demo: ack read failed\n");
      return 9;
    }
  }
  close(ack_pipe[0]);
  say("subspace_mp_demo: publisher ok\n");

  for (int i = 0; i < 2; i++) {
    int st = 0;
    if (waitpid(kids[i], &st, 0) != kids[i]) {
      say("subspace_mp_demo: waitpid failed\n");
      return 10;
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
      say(std::format("subspace_mp_demo: sub{} exited {}\n", i,
                      WIFEXITED(st) ? WEXITSTATUS(st) : st));
      return 11;
    }
  }

  say("subspace_mp_demo: ok\n");
  return 0;
}
