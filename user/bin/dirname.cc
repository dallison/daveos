/*
 * /bin/dirname — strip last component from a path.
 *
 *   dirname PATH...
 */
#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>

namespace {

class Dirname {
 public:
  static void usage() { std::println(stderr, "usage: dirname PATH..."); }

  static std::string strip(std::string_view path) {
    if (path.empty()) {
      return ".";
    }
    while (path.size() > 1 && path.back() == '/') {
      path.remove_suffix(1);
    }
    auto slash = path.find_last_of('/');
    if (slash == std::string_view::npos) {
      return ".";
    }
    if (slash == 0) {
      return "/";
    }
    return std::string(path.substr(0, slash));
  }

  int run(int argc, char** argv) const {
    if (argc < 2) {
      usage();
      return 1;
    }
    for (int i = 1; i < argc; i++) {
      if (std::strcmp(argv[i], "-h") == 0 ||
          std::strcmp(argv[i], "--help") == 0) {
        usage();
        return 0;
      }
      std::println("{}", strip(argv[i]));
    }
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) { return Dirname{}.run(argc, argv); }
