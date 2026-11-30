/*
 * /bin/uname — print system information.
 *
 *   uname [-amnrsv]
 */
#include <sys/utsname.h>

#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Uname {
 public:
  struct Options {
    bool sysname = false;
    bool nodename = false;
    bool release = false;
    bool version = false;
    bool machine = false;
    bool all = false;
  };

  static void usage() { std::println(stderr, "usage: uname [-amnrsv]"); }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    if (argc == 1) {
      o.sysname = true;
      return o;
    }
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (!a.starts_with("-") || a.size() < 2) {
        usage();
        return std::nullopt;
      }
      for (char c : a.substr(1)) {
        switch (c) {
          case 'a':
            o.all = true;
            break;
          case 's':
            o.sysname = true;
            break;
          case 'n':
            o.nodename = true;
            break;
          case 'r':
            o.release = true;
            break;
          case 'v':
            o.version = true;
            break;
          case 'm':
            o.machine = true;
            break;
          default:
            std::println(stderr, "uname: invalid option -- '{}'", c);
            return std::nullopt;
        }
      }
    }
    if (o.all) {
      o.sysname = o.nodename = o.release = o.version = o.machine = true;
    }
    if (!(o.sysname || o.nodename || o.release || o.version || o.machine)) {
      o.sysname = true;
    }
    return o;
  }

  int run(const Options& opt) const {
    struct utsname u{};
    if (uname(&u) != 0) {
      std::println(stderr, "uname: failed");
      return 1;
    }
    std::vector<std::string_view> parts;
    if (opt.sysname) {
      parts.push_back(u.sysname);
    }
    if (opt.nodename) {
      parts.push_back(u.nodename);
    }
    if (opt.release) {
      parts.push_back(u.release);
    }
    if (opt.version) {
      parts.push_back(u.version);
    }
    if (opt.machine) {
      parts.push_back(u.machine);
    }
    for (size_t i = 0; i < parts.size(); i++) {
      if (i) {
        std::print(" ");
      }
      std::print("{}", parts[i]);
    }
    std::println("");
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Uname::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Uname{}.run(*opt);
}
