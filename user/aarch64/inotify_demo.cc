/*
 * inotify smoke (TODO 341): directory create/modify/rename/delete, poll,
 * and IN_IGNORED after inotify_rm_watch.
 */
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <expected>
#include <string_view>

namespace {

class UniqueFd {
 public:
  UniqueFd() = default;
  explicit UniqueFd(int fd) : fd_(fd) {}
  UniqueFd(const UniqueFd&) = delete;
  UniqueFd& operator=(const UniqueFd&) = delete;
  ~UniqueFd() {
    if (fd_ >= 0) {
      close(fd_);
    }
  }
  [[nodiscard]] int get() const { return fd_; }
  [[nodiscard]] explicit operator bool() const { return fd_ >= 0; }

 private:
  int fd_ = -1;
};

struct Seen {
  bool create = false;
  bool modify = false;
  bool moved_from = false;
  bool moved_to = false;
  bool del = false;
  bool ignored = false;
  uint32_t from_cookie = 0;
  uint32_t to_cookie = 0;
};

class InotifyDemo {
 public:
  [[nodiscard]] int run() {
    cleanup();
    if (mkdir("/tmp/inotify_demo", 0755) != 0) {
      return fail(10);
    }
    UniqueFd in(inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
    if (!in) {
      cleanup();
      return fail(11);
    }
    int wd = inotify_add_watch(in.get(), "/tmp/inotify_demo",
                               IN_CREATE | IN_MODIFY | IN_DELETE | IN_MOVE);
    if (wd < 0) {
      cleanup();
      return fail(12);
    }
    UniqueFd file(open("/tmp/inotify_demo/a", O_CREAT | O_RDWR, 0644));
    if (!file) {
      cleanup();
      return fail(13);
    }
    if (write(file.get(), "hi", 2) != 2) {
      cleanup();
      return fail(14);
    }
    if (rename("/tmp/inotify_demo/a", "/tmp/inotify_demo/b") != 0) {
      cleanup();
      return fail(15);
    }
    if (unlink("/tmp/inotify_demo/b") != 0) {
      cleanup();
      return fail(16);
    }
    pollfd pfd{};
    pfd.fd = in.get();
    pfd.events = POLLIN;
    if (poll(&pfd, 1, 1000) <= 0 || (pfd.revents & POLLIN) == 0) {
      cleanup();
      return fail(17);
    }
    auto seen = drain(in.get());
    if (!seen) {
      cleanup();
      return fail(seen.error());
    }
    if (!seen->create || !seen->modify || !seen->moved_from ||
        !seen->moved_to || !seen->del || seen->from_cookie == 0 ||
        seen->from_cookie != seen->to_cookie) {
      cleanup();
      return fail(18);
    }
    if (inotify_rm_watch(in.get(), wd) != 0) {
      cleanup();
      return fail(19);
    }
    auto after = drain(in.get());
    if (!after || !after->ignored) {
      cleanup();
      return fail(20);
    }
    cleanup();
    printf("inotify_demo ok\n");
    return 0;
  }

 private:
  static int fail(int code) {
    printf("inotify_demo FAIL %d\n", code);
    return code;
  }

  static void cleanup() {
    (void)unlink("/tmp/inotify_demo/a");
    (void)unlink("/tmp/inotify_demo/b");
    (void)rmdir("/tmp/inotify_demo");
  }

  [[nodiscard]] static std::expected<Seen, int> drain(int fd) {
    Seen seen{};
    std::array<char, 1024> buf{};
    for (;;) {
      ssize_t n = read(fd, buf.data(), buf.size());
      if (n < 0) {
        break;
      }
      if (n == 0) {
        break;
      }
      size_t off = 0;
      while (off + sizeof(inotify_event) <= static_cast<size_t>(n)) {
        auto* ev = reinterpret_cast<inotify_event*>(buf.data() + off);
        if ((ev->mask & IN_CREATE) != 0) {
          seen.create = true;
        }
        if ((ev->mask & IN_MODIFY) != 0) {
          seen.modify = true;
        }
        if ((ev->mask & IN_MOVED_FROM) != 0) {
          seen.moved_from = true;
          seen.from_cookie = ev->cookie;
        }
        if ((ev->mask & IN_MOVED_TO) != 0) {
          seen.moved_to = true;
          seen.to_cookie = ev->cookie;
        }
        if ((ev->mask & IN_DELETE) != 0) {
          seen.del = true;
        }
        if ((ev->mask & IN_IGNORED) != 0) {
          seen.ignored = true;
        }
        off += sizeof(inotify_event) + ev->len;
      }
    }
    return seen;
  }
};

}  // namespace

int main() { return InotifyDemo{}.run(); }
