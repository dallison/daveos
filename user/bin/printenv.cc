/*
 * /bin/printenv — print all or selected environment variables.
 *
 *   printenv [NAME...]
 */
#include <cstdlib>
#include <cstring>
#include <print>
#include <string_view>

extern char** environ;

namespace {

class Printenv {
 public:
  static void usage() { std::println(stderr, "usage: printenv [NAME...]"); }

  int run(int argc, char** argv) const {
    if (argc >= 2 &&
        (std::strcmp(argv[1], "-h") == 0 ||
         std::strcmp(argv[1], "--help") == 0)) {
      usage();
      return 0;
    }
    if (argc <= 1) {
      for (char** e = environ; e != nullptr && *e != nullptr; e++) {
        std::println("{}", *e);
      }
      return 0;
    }
    int status = 0;
    for (int i = 1; i < argc; i++) {
      const char* v = getenv(argv[i]);
      if (v == nullptr) {
        status = 1;
        continue;
      }
      std::println("{}", v);
    }
    return status;
  }
};

}  // namespace

int main(int argc, char** argv) { return Printenv{}.run(argc, argv); }
