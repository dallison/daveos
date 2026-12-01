/*
 * /bin/hostname — show or set the system hostname.
 *
 *   hostname [-s] [NAME]
 */
#include <fcntl.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <string_view>

namespace {

class Hostname {
 public:
  struct Options {
    bool short_name = false;
    const char* set_name = nullptr;
  };

  static void usage() {
    std::println(stderr, "usage: hostname [-s] [NAME]");
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-s") {
        o.short_name = true;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "hostname: invalid option '{}'", a);
        return std::nullopt;
      }
      o.set_name = argv[i];
    }
    return o;
  }

  int run(const Options& opt) const {
    if (opt.set_name != nullptr) {
      /* One write: the proc file replaces the whole value, it does not append. */
      char body[66];
      size_t n = strlen(opt.set_name);
      if (n == 0 || n + 2 > sizeof(body)) {
        std::println(stderr, "hostname: invalid name");
        return 1;
      }
      memcpy(body, opt.set_name, n);
      body[n] = '\n';
      int fd = ::open("/proc/sys/kernel/hostname", O_WRONLY);
      if (fd < 0) {
        std::println(stderr, "hostname: cannot set hostname");
        return 1;
      }
      ssize_t wr = ::write(fd, body, n + 1);
      ::close(fd);
      if (wr < 0 || static_cast<size_t>(wr) != n + 1) {
        std::println(stderr, "hostname: cannot set hostname");
        return 1;
      }
      return 0;
    }
    char buf[256];
    if (gethostname(buf, sizeof(buf)) != 0) {
      std::println(stderr, "hostname: cannot get hostname");
      return 1;
    }
    buf[sizeof(buf) - 1] = '\0';
    std::string_view name = buf;
    if (opt.short_name) {
      auto dot = name.find('.');
      if (dot != std::string_view::npos) {
        name = name.substr(0, dot);
      }
    }
    std::println("{}", name);
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Hostname::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Hostname{}.run(*opt);
}
