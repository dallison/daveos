/*
 * /bin/truncate — shrink or extend the size of a file.
 *
 *   truncate [-c] -s SIZE file...
 *
 * SIZE may be absolute, or relative with leading + / -.
 * Suffixes: K M G (1024-based).
 */
#include "line_io.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <print>
#include <string_view>
#include <vector>

namespace {

class Truncate {
 public:
  struct Options {
    bool no_create = false;
    bool relative = false;
    int sign = 1; /* +1 grow, -1 shrink when relative */
    long long size = 0;
    std::vector<const char*> files;
  };

  static void usage() {
    std::println(stderr, "usage: truncate [-c] -s SIZE file...");
  }

  static std::optional<long long> parse_size(std::string_view s, bool* relative,
                                            int* sign) {
    *relative = false;
    *sign = 1;
    if (s.empty()) {
      return std::nullopt;
    }
    if (s[0] == '+' || s[0] == '-') {
      *relative = true;
      *sign = (s[0] == '-') ? -1 : 1;
      s.remove_prefix(1);
    }
    if (s.empty()) {
      return std::nullopt;
    }
    long long mul = 1;
    char last = s.back();
    if (last == 'K' || last == 'k') {
      mul = 1024;
      s.remove_suffix(1);
    } else if (last == 'M' || last == 'm') {
      mul = 1024 * 1024;
      s.remove_suffix(1);
    } else if (last == 'G' || last == 'g') {
      mul = 1024ll * 1024 * 1024;
      s.remove_suffix(1);
    }
    auto v = binutil::parse_ll(s);
    if (!v || *v < 0) {
      return std::nullopt;
    }
    return *v * mul;
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    bool have_size = false;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-c") {
        o.no_create = true;
        continue;
      }
      if (a == "-s") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        auto v = parse_size(argv[++i], &o.relative, &o.sign);
        if (!v) {
          std::println(stderr, "truncate: invalid size");
          return std::nullopt;
        }
        o.size = *v;
        have_size = true;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "truncate: invalid option '{}'", a);
        return std::nullopt;
      }
      o.files.push_back(argv[i]);
    }
    if (!have_size || o.files.empty()) {
      usage();
      return std::nullopt;
    }
    return o;
  }

  int run(const Options& opt) const {
    int status = 0;
    for (const char* path : opt.files) {
      struct stat st{};
      bool exists = ::stat(path, &st) == 0;
      if (!exists && opt.no_create) {
        continue;
      }
      int fd = open(path, O_WRONLY | O_CREAT, 0666);
      if (fd < 0) {
        std::println(stderr, "truncate: cannot open '{}'", path);
        status = 1;
        continue;
      }
      long long target = opt.size;
      if (opt.relative) {
        if (::fstat(fd, &st) != 0) {
          close(fd);
          status = 1;
          continue;
        }
        target = static_cast<long long>(st.st_size) + opt.sign * opt.size;
        if (target < 0) {
          target = 0;
        }
      }
      if (::ftruncate(fd, target) != 0) {
        std::println(stderr, "truncate: cannot truncate '{}'", path);
        status = 1;
      }
      close(fd);
    }
    return status;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Truncate::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Truncate{}.run(*opt);
}
