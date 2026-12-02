/*
 * /bin/dmesg — print the kernel log ring.
 *
 *   dmesg [-c] [-C] [-n LEVEL]
 *
 * The ring is also readable at /dev/kmsg (a snapshot from open). LEVEL 0
 * stops mirroring new messages to the console; 1–8 sends every message.
 */
#include <fcntl.h>
#include <syscall.h>
#include <unistd.h>

#include <cstdlib>
#include <optional>
#include <print>
#include <string>
#include <string_view>

namespace {

/* Linux syslog(2) actions (aarch64 __NR_syslog). */
constexpr int k_read_all = 3;
constexpr int k_read_clear = 4;
constexpr int k_clear = 5;
constexpr int k_console_level = 8;
constexpr int k_size_buffer = 10;

class Dmesg {
 public:
  struct Options {
    bool print_log = true;
    bool clear_only = false;
    bool read_clear = false;
    bool set_level = false;
    int level = 1;
  };

  static void usage() {
    std::println(stderr,
                 "usage: dmesg [-c] [-C] [-n LEVEL]\n"
                 "  -c        print the kernel log, then clear it\n"
                 "  -C        clear the kernel log\n"
                 "  -n LEVEL  console mirror: 0 off, 1-8 on");
  }

  static std::optional<int> parse_level(std::string_view s) {
    if (s.empty()) {
      return std::nullopt;
    }
    int v = 0;
    for (char c : s) {
      if (c < '0' || c > '9') {
        return std::nullopt;
      }
      v = v * 10 + (c - '0');
      if (v > 8) {
        return std::nullopt;
      }
    }
    return v;
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-c") {
        o.read_clear = true;
        o.clear_only = false;
        o.print_log = true;
        continue;
      }
      if (a == "-C") {
        if (!o.read_clear) {
          o.clear_only = true;
          o.print_log = false;
        }
        continue;
      }
      if (a == "-n") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        auto level = parse_level(argv[++i]);
        if (!level) {
          std::println(stderr, "dmesg: invalid level");
          return std::nullopt;
        }
        o.set_level = true;
        o.level = *level;
        continue;
      }
      std::println(stderr, "dmesg: invalid option '{}'", a);
      return std::nullopt;
    }
    /* -n alone sets the console and does not print. */
    if (o.set_level && !o.read_clear && !o.clear_only) {
      o.print_log = false;
    }
    return o;
  }

  static long syslog(int action, char* buf, long len) {
    return ::syscall(SYS_syslog, static_cast<long>(action), buf, len);
  }

  static bool set_level(int level) {
    if (syslog(k_console_level, nullptr, level) < 0) {
      std::println(stderr, "dmesg: cannot set console");
      return false;
    }
    return true;
  }

  static bool clear_log() {
    if (syslog(k_clear, nullptr, 0) < 0) {
      std::println(stderr, "dmesg: cannot clear log");
      return false;
    }
    return true;
  }

  /* /dev/kmsg is the same ring. A failed open is a broken device node. */
  static bool kmsg_readable() {
    int fd = ::open("/dev/kmsg", O_RDONLY);
    if (fd < 0) {
      std::println(stderr, "dmesg: cannot open /dev/kmsg");
      return false;
    }
    char buf[256];
    for (;;) {
      ssize_t n = ::read(fd, buf, sizeof(buf));
      if (n < 0) {
        ::close(fd);
        std::println(stderr, "dmesg: cannot read /dev/kmsg");
        return false;
      }
      if (n == 0) {
        break;
      }
    }
    ::close(fd);
    return true;
  }

  int run(const Options& opt) const {
    if (opt.set_level && !set_level(opt.level)) {
      return 1;
    }
    if (opt.clear_only) {
      return clear_log() ? 0 : 1;
    }
    if (!opt.print_log) {
      return 0;
    }

    long cap = syslog(k_size_buffer, nullptr, 0);
    if (cap <= 0) {
      std::println(stderr, "dmesg: cannot read kernel log");
      return 1;
    }
    std::string buf(static_cast<size_t>(cap), '\0');
    int action = opt.read_clear ? k_read_clear : k_read_all;
    long n = syslog(action, buf.data(), cap);
    if (n < 0) {
      std::println(stderr, "dmesg: cannot read kernel log");
      return 1;
    }
    if (!kmsg_readable()) {
      return 1;
    }
    size_t off = 0;
    size_t total = static_cast<size_t>(n);
    while (off < total) {
      ssize_t w = ::write(STDOUT_FILENO, buf.data() + off, total - off);
      if (w < 0) {
        std::println(stderr, "dmesg: write failed");
        return 1;
      }
      if (w == 0) {
        break;
      }
      off += static_cast<size_t>(w);
    }
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Dmesg::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Dmesg{}.run(*opt);
}
