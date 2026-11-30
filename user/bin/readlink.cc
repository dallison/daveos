/*
 * /bin/readlink — print symlink value (or canonical path with -f).
 *
 *   readlink [-fn] path...
 */
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Readlink {
 public:
  struct Options {
    bool canonicalize = false;
    bool no_newline = false;
    std::vector<const char*> paths;
  };

  static void usage() {
    std::println(stderr, "usage: readlink [-fn] path...");
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a.starts_with("-") && a != "-") {
        for (char c : a.substr(1)) {
          switch (c) {
            case 'f':
              o.canonicalize = true;
              break;
            case 'n':
              o.no_newline = true;
              break;
            default:
              std::println(stderr, "readlink: invalid option -- '{}'", c);
              return std::nullopt;
          }
        }
        continue;
      }
      o.paths.push_back(argv[i]);
    }
    if (o.paths.empty()) {
      usage();
      return std::nullopt;
    }
    return o;
  }

  int run(const Options& opt) const {
    int status = 0;
    bool first = true;
    for (const char* path : opt.paths) {
      std::string out;
      if (opt.canonicalize) {
        char buf[4096];
        char* r = ::realpath(path, buf);
        if (r == nullptr) {
          status = 1;
          continue;
        }
        out = r;
      } else {
        char buf[4096];
        ssize_t n = ::readlink(path, buf, sizeof(buf) - 1);
        if (n < 0) {
          status = 1;
          continue;
        }
        buf[n] = '\0';
        out = buf;
      }
      if (!first && !opt.no_newline) {
        /* multiple paths: each on its own line unless -n */
      }
      if (opt.no_newline) {
        if (!first) {
          std::print(" ");
        }
        std::print("{}", out);
      } else {
        std::println("{}", out);
      }
      first = false;
    }
    if (opt.no_newline && !first) {
      /* no trailing newline by design */
    }
    return status;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Readlink::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Readlink{}.run(*opt);
}
