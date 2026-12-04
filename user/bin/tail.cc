/*
 * /bin/tail — print the last N lines (or bytes) of files.
 *
 *   tail [-f] [-n N | -c N] [file...]
 *
 * -f keeps reading. A regular file is polled once a second; a pipe blocks
 * in read until the writer closes it.
 */
#include "line_io.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Tail {
 public:
  struct Options {
    long long count = 10;
    bool bytes = false;
    bool follow = false;
    std::vector<const char*> files;
  };

  static void usage() {
    std::println(stderr, "usage: tail [-f] [-n lines | -c bytes] [file...]");
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-f") {
        o.follow = true;
        continue;
      }
      if (a == "-n" || a == "-c") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        auto v = binutil::parse_ll(argv[++i]);
        if (!v || *v < 0) {
          std::println(stderr, "tail: invalid count");
          return std::nullopt;
        }
        o.count = *v;
        o.bytes = (a == "-c");
        continue;
      }
      if (a.size() > 2 && a[0] == '-' && (a[1] == 'n' || a[1] == 'c')) {
        auto v = binutil::parse_ll(a.substr(2));
        if (!v || *v < 0) {
          std::println(stderr, "tail: invalid count");
          return std::nullopt;
        }
        o.count = *v;
        o.bytes = (a[1] == 'c');
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "tail: invalid option '{}'", a);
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
        std::println(stderr, "tail: {}: {}", path, binutil::io_err_msg(fd.error()));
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
      if (opt.follow && status == 0 && !follow(*fd)) {
        status = 1;
      }
      binutil::close_input(*fd);
    }
    return status;
  }

 private:
  static bool emit_lines(int fd, long long n) {
    auto lines = binutil::read_all_lines(fd);
    if (!lines) {
      return false;
    }
    size_t start = 0;
    if (static_cast<long long>(lines->size()) > n) {
      start = lines->size() - static_cast<size_t>(n);
    }
    for (size_t i = start; i < lines->size(); i++) {
      if (!binutil::write_line(1, (*lines)[i])) {
        return false;
      }
    }
    return true;
  }

  static bool emit_bytes(int fd, long long n) {
    std::string data;
    char chunk[4096];
    for (;;) {
      ssize_t got = ::read(fd, chunk, sizeof(chunk));
      if (got < 0) {
        return false;
      }
      if (got == 0) {
        break;
      }
      data.append(chunk, static_cast<size_t>(got));
    }
    size_t start = 0;
    if (static_cast<long long>(data.size()) > n) {
      start = data.size() - static_cast<size_t>(n);
    }
    return binutil::write_all(1, std::string_view(data).substr(start));
  }

  /* After the initial tail, keep copying new bytes. */
  static bool follow(int fd) {
    for (;;) {
      char buf[4096];
      ssize_t n = ::read(fd, buf, sizeof(buf));
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      if (n > 0) {
        if (!binutil::write_all(1, std::string_view(buf, static_cast<size_t>(n)))) {
          return false;
        }
        continue;
      }
      struct stat st{};
      if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        off_t cur = ::lseek(fd, 0, SEEK_CUR);
        if (cur >= 0 && static_cast<off_t>(st.st_size) < cur) {
          if (::lseek(fd, 0, SEEK_SET) < 0) {
            return false;
          }
        }
        ::sleep(1);
        continue;
      }
      return true;
    }
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Tail::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Tail{}.run(*opt);
}
