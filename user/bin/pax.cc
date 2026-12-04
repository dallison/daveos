/*
 * /bin/pax — a ustar archive tool with the same format as /bin/tar.
 *
 *   pax -w [-v] [-f archive] path...
 *   pax -r [-v] [-f archive]
 *   pax [-v] [-f archive]
 *
 * -w writes, -r reads, and neither lists. This is not a copy-mode pax:
 * -r and -w together are rejected. Patterns on extract are ignored; the
 * whole archive is extracted.
 */
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Pax {
 public:
  static void usage() {
    std::println(stderr, "usage: pax -w [-v] [-f archive] path...");
    std::println(stderr, "       pax -r [-v] [-f archive]");
    std::println(stderr, "       pax [-v] [-f archive]");
  }

  int run(int argc, char** argv) const {
    bool write = false;
    bool read = false;
    bool verbose = false;
    const char* archive = nullptr;
    std::vector<const char*> paths;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        return 0;
      }
      if (a.starts_with("-") && a.size() > 1) {
        for (char c : a.substr(1)) {
          if (c == 'w') {
            write = true;
          } else if (c == 'r') {
            read = true;
          } else if (c == 'v') {
            verbose = true;
          } else if (c == 'f') {
            if (i + 1 >= argc) {
              usage();
              return 1;
            }
            archive = argv[++i];
          } else {
            std::println(stderr, "pax: invalid option -- '{}'", c);
            return 1;
          }
        }
        continue;
      }
      paths.push_back(argv[i]);
    }
    if (write && read) {
      std::println(stderr, "pax: copy mode is not supported");
      return 1;
    }
    if (write && paths.empty()) {
      usage();
      return 1;
    }
    std::string flags = "-";
    flags.push_back(write ? 'c' : (read ? 'x' : 't'));
    if (verbose) {
      flags.push_back('v');
    }
    if (archive != nullptr) {
      flags.push_back('f');
    }
    std::vector<char*> av;
    av.push_back(const_cast<char*>("tar"));
    av.push_back(flags.data());
    if (archive != nullptr) {
      av.push_back(const_cast<char*>(archive));
    }
    if (write) {
      for (const char* path : paths) {
        av.push_back(const_cast<char*>(path));
      }
    }
    av.push_back(nullptr);
    execv("/bin/tar", av.data());
    std::println(stderr, "pax: cannot run /bin/tar");
    return 127;
  }
};

}  // namespace

int main(int argc, char** argv) { return Pax{}.run(argc, argv); }
