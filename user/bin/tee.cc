/*
 * /bin/tee — copy stdin to stdout and files.
 *
 *   tee [-a] [file...]
 */
#include "line_io.h"

#include <fcntl.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <print>
#include <string_view>
#include <vector>

namespace {

class Tee {
 public:
  struct Options {
    bool append = false;
    std::vector<const char*> files;
  };

  static void usage() { std::println(stderr, "usage: tee [-a] [file...]"); }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-a") {
        o.append = true;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "tee: invalid option '{}'", a);
        return std::nullopt;
      }
      o.files.push_back(argv[i]);
    }
    return o;
  }

  int run(const Options& opt) const {
    std::vector<int> fds;
    fds.reserve(opt.files.size());
    int status = 0;
    int flags = O_WRONLY | O_CREAT | (opt.append ? O_APPEND : O_TRUNC);
    for (const char* path : opt.files) {
      int fd = open(path, flags, 0666);
      if (fd < 0) {
        std::println(stderr, "tee: cannot open '{}'", path);
        status = 1;
        continue;
      }
      fds.push_back(fd);
    }

    char buf[4096];
    for (;;) {
      ssize_t n = ::read(0, buf, sizeof(buf));
      if (n < 0) {
        status = 1;
        break;
      }
      if (n == 0) {
        break;
      }
      std::string_view chunk(buf, static_cast<size_t>(n));
      if (!binutil::write_all(1, chunk)) {
        status = 1;
      }
      for (int fd : fds) {
        if (!binutil::write_all(fd, chunk)) {
          status = 1;
        }
      }
    }
    for (int fd : fds) {
      close(fd);
    }
    return status;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Tee::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Tee{}.run(*opt);
}
