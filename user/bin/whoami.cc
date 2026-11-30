/*
 * /bin/whoami — print effective userid name.
 */
#include <pwd.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <print>

namespace {

class Whoami {
 public:
  static void usage() { std::println(stderr, "usage: whoami"); }

  int run(int argc, char** argv) const {
    for (int i = 1; i < argc; i++) {
      if (std::strcmp(argv[i], "-h") == 0 ||
          std::strcmp(argv[i], "--help") == 0) {
        usage();
        return 0;
      }
      usage();
      return 1;
    }
    uid_t uid = geteuid();
    passwd* pw = getpwuid(uid);
    if (pw != nullptr && pw->pw_name != nullptr) {
      std::println("{}", pw->pw_name);
    } else {
      std::println("{}", static_cast<unsigned>(uid));
    }
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) { return Whoami{}.run(argc, argv); }
