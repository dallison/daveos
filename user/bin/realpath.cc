/*
 * /bin/realpath — print resolved absolute pathnames.
 *
 *   realpath [-qe] path...
 */
#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <string_view>
#include <vector>

namespace {

class Realpath {
 public:
  struct Options {
    bool quiet = false;
    bool canonicalize_existing = false;
    std::vector<const char*> paths;
  };

  static void usage() {
    std::println(stderr, "usage: realpath [-qe] path...");
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-q") {
        o.quiet = true;
        continue;
      }
      if (a == "-e") {
        o.canonicalize_existing = true;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "realpath: invalid option '{}'", a);
        return std::nullopt;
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
    char buf[4096];
    for (const char* path : opt.paths) {
      char* r = ::realpath(path, buf);
      if (r == nullptr) {
        if (!opt.quiet) {
          std::println(stderr, "realpath: {}: No such file or directory",
                       path);
        }
        status = 1;
        continue;
      }
      if (opt.canonicalize_existing) {
        /* realpath already requires existence on DaveOS. */
      }
      std::println("{}", r);
    }
    return status;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Realpath::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Realpath{}.run(*opt);
}
