/*
 * /bin/mktemp — create a temporary file or directory.
 *
 *   mktemp [-d] [-q] [TEMPLATE]
 *
 * TEMPLATE must end in at least 3 X's (default: /tmp/tmp.XXXXXX).
 */
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <string>
#include <string_view>

namespace {

class Mktemp {
 public:
  struct Options {
    bool directory = false;
    bool quiet = false;
    std::string tmpl = "/tmp/tmp.XXXXXX";
  };

  static void usage() {
    std::println(stderr, "usage: mktemp [-d] [-q] [TEMPLATE]");
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    bool have_tmpl = false;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-d") {
        o.directory = true;
        continue;
      }
      if (a == "-q") {
        o.quiet = true;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "mktemp: invalid option '{}'", a);
        return std::nullopt;
      }
      o.tmpl = argv[i];
      have_tmpl = true;
      (void)have_tmpl;
    }
    size_t xs = 0;
    for (auto it = o.tmpl.rbegin(); it != o.tmpl.rend() && *it == 'X'; ++it) {
      xs++;
    }
    if (xs < 3) {
      if (!o.quiet) {
        std::println(stderr, "mktemp: template must end in XXX");
      }
      return std::nullopt;
    }
    return o;
  }

  static char rand_char() {
    static unsigned seed = 1;
    seed = seed * 1103515245u + 12345u;
    constexpr char alphabet[] =
        "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    return alphabet[(seed >> 16) % (sizeof(alphabet) - 1)];
  }

  int run(const Options& opt) const {
    std::string path = opt.tmpl;
    size_t xs = 0;
    for (auto it = path.rbegin(); it != path.rend() && *it == 'X'; ++it) {
      xs++;
    }
    for (int attempt = 0; attempt < 1000; attempt++) {
      for (size_t i = 0; i < xs; i++) {
        path[path.size() - xs + i] = rand_char();
      }
      if (opt.directory) {
        if (::mkdir(path.c_str(), 0700) == 0) {
          std::println("{}", path);
          return 0;
        }
      } else {
        int fd = open(path.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
          close(fd);
          std::println("{}", path);
          return 0;
        }
      }
    }
    if (!opt.quiet) {
      std::println(stderr, "mktemp: failed to create");
    }
    return 1;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Mktemp::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Mktemp{}.run(*opt);
}
