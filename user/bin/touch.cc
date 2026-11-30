/*
 * /bin/touch — update access/modification times, create empty files.
 *
 *   touch [-c] file...
 */
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>
#include <print>
#include <vector>

#include "line_io.h"

namespace {

class Touch {
 public:
  struct Options {
    bool no_create = false;
    std::vector<const char*> files;
  };

  static void usage() { std::println(stderr, "usage: touch [-c] file..."); }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-c" || a == "--no-create") {
        o.no_create = true;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "touch: invalid option '{}'", a);
        usage();
        return std::nullopt;
      }
      o.files.push_back(argv[i]);
    }
    if (o.files.empty()) {
      usage();
      return std::nullopt;
    }
    return o;
  }

  int run(const Options& opt) const {
    int status = 0;
    for (const char* path : opt.files) {
      struct stat st{};
      if (stat(path, &st) == 0) {
        /* DaveOS has no utimensat yet; rewrite size-preserving truncate dance
         * is unnecessary — opening O_WRONLY updates ctime; append 0 bytes. */
        int fd = open(path, O_WRONLY);
        if (fd < 0) {
          std::println(stderr, "touch: cannot touch '{}'", path);
          status = 1;
          continue;
        }
        (void)close(fd);
        continue;
      }
      if (opt.no_create) {
        continue;
      }
      int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0666);
      if (fd < 0) {
        fd = open(path, O_WRONLY | O_CREAT, 0666);
      }
      if (fd < 0) {
        std::println(stderr, "touch: cannot create '{}'", path);
        status = 1;
        continue;
      }
      close(fd);
    }
    return status;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Touch::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Touch{}.run(*opt);
}
