/*
 * /bin/sync — flush filesystem buffers (best-effort on DaveOS).
 *
 * DaveOS has no sync(2)/fsync(2) yet; this utility succeeds after a
 * no-op so scripts that call sync keep working.
 */
#include <cstdlib>
#include <cstring>
#include <print>
#include <string_view>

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
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) { return Sync{}.run(argc, argv); }
