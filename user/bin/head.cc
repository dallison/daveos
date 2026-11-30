/*
 * /bin/head — print the first N lines (or bytes) of files.
 *
 *   head [-n N | -c N] [file...]
 */
#include "line_io.h"

#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Head {
 public:
  struct Options {
    long long count = 10;
    bool bytes = false;
    std::vector<const char*> files;
  };

  static void usage() {
    std::println(stderr, "usage: head [-n lines | -c bytes] [file...]");
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-n" || a == "-c") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        auto v = binutil::parse_ll(argv[++i]);
        if (!v || *v < 0) {
          std::println(stderr, "head: invalid count");
          return std::nullopt;
        }
        o.count = *v;
        o.bytes = (a == "-c");
        continue;
      }
      if (a.size() > 2 && a[0] == '-' && (a[1] == 'n' || a[1] == 'c')) {
        auto v = binutil::parse_ll(a.substr(2));
        if (!v || *v < 0) {
          std::println(stderr, "head: invalid count");
          return std::nullopt;
        }
        o.count = *v;
        o.bytes = (a[1] == 'c');
        continue;
      }
      if (a.size() >= 2 && a[0] == '-' && a[1] >= '0' && a[1] <= '9') {
        auto v = binutil::parse_ll(a.substr(1));
        if (!v || *v < 0) {
          std::println(stderr, "head: invalid count");
          return std::nullopt;
        }
        o.count = *v;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "head: invalid option '{}'", a);
        usage();
        return std::nullopt;
      }
      o.files.push_back(argv[i]);
    }
    if (o.files.empty()) {
      o.files.push_back("-");
    }
    return o;
  }

  int run(const Options& opt) const {
    int status = 0;
    const bool multi = opt.files.size() > 1;
    for (size_t i = 0; i < opt.files.size(); i++) {
      const char* path = opt.files[i];
      auto fd = binutil::open_input(path);
      if (!fd) {
        std::println(stderr, "head: {}: {}", path, binutil::io_err_msg(fd.error()));
        status = 1;
        continue;
      }
      if (multi) {
        if (i > 0) {
          std::println();
        }
        std::println("==> {} <==", path);
      }
      if (opt.bytes) {
        if (!emit_bytes(*fd, opt.count)) {
          status = 1;
        }
      } else if (!emit_lines(*fd, opt.count)) {
        status = 1;
      }
      binutil::close_input(*fd);
    }
    return status;
  }

 private:
  static bool emit_lines(int fd, long long n) {
    binutil::LineReader r(fd);
    for (long long i = 0; i < n; i++) {
      auto line = r.next();
      if (!line) {
        return false;
      }
      if (!line->has_value()) {
        break;
      }
      if (!binutil::write_line(1, **line)) {
        return false;
      }
    }
    return true;
  }

  static bool emit_bytes(int fd, long long n) {
    char buf[4096];
    long long left = n;
    while (left > 0) {
      size_t chunk = sizeof(buf);
      if (static_cast<long long>(chunk) > left) {
        chunk = static_cast<size_t>(left);
      }
      ssize_t got = ::read(fd, buf, chunk);
      if (got < 0) {
        return false;
      }
      if (got == 0) {
        break;
      }
      if (!binutil::write_all(1, {buf, static_cast<size_t>(got)})) {
        return false;
      }
      left -= got;
    }
    return true;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Head::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Head{}.run(*opt);
}
