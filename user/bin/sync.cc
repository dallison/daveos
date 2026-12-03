/*
 * /bin/sync — flush filesystem buffers via sync(2).
 */
#include <cstdlib>
#include <cstring>
#include <print>
#include <string_view>
#include <unistd.h>

namespace {

class Sync {
 public:
  static void usage() { std::println(stderr, "usage: sync"); }

  int run(int argc, char** argv) const {
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        return 0;
      }
      std::println(stderr, "sync: ignoring argument '{}'", a);
    }
    sync();
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) { return Sync{}.run(argc, argv); }
