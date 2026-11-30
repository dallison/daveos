/*
 * /bin/basename — strip directory and optional suffix.
 *
 *   basename PATH [SUFFIX]
 *   basename -a PATH...
 *   basename -s SUFFIX PATH...
 */
#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Basename {
 public:
  struct Options {
    std::string_view suffix;
    bool multiple = false;
    std::vector<const char*> paths;
  };

  static void usage() {
    std::println(stderr, "usage: basename PATH [SUFFIX]");
    std::println(stderr, "       basename -a [-s SUFFIX] PATH...");
  }

  static std::string strip(std::string_view path, std::string_view suffix) {
    if (path.empty()) {
      return ".";
    }
    while (path.size() > 1 && path.back() == '/') {
      path.remove_suffix(1);
    }
    auto slash = path.find_last_of('/');
    if (slash != std::string_view::npos) {
      path.remove_prefix(slash + 1);
    }
    if (!suffix.empty() && path.size() > suffix.size() &&
        path.ends_with(suffix)) {
      path.remove_suffix(suffix.size());
    }
    return std::string(path);
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-a") {
        o.multiple = true;
        continue;
      }
      if (a == "-s") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        o.suffix = argv[++i];
        o.multiple = true;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "basename: invalid option '{}'", a);
        return std::nullopt;
      }
      o.paths.push_back(argv[i]);
    }
    if (o.paths.empty()) {
      usage();
      return std::nullopt;
    }
    if (!o.multiple && o.paths.size() == 2 && o.suffix.empty()) {
      o.suffix = o.paths[1];
      o.paths.resize(1);
    }
    return o;
  }

  int run(const Options& opt) const {
    for (const char* p : opt.paths) {
      std::println("{}", strip(p, opt.suffix));
    }
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Basename::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Basename{}.run(*opt);
}
