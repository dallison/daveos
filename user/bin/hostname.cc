/*
 * /bin/hostname — show or set the system hostname.
 *
 *   hostname [-s] [NAME]
 */
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <string_view>

namespace {

class Hostname {
 public:
  struct Options {
    bool short_name = false;
    const char* set_name = nullptr;
  };

  static void usage() {
    std::println(stderr, "usage: hostname [-s] [NAME]");
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-s") {
        o.short_name = true;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "hostname: invalid option '{}'", a);
        return std::nullopt;
      }
      o.set_name = argv[i];
    }
    return o;
  }

  int run(const Options& opt) const {
    if (opt.set_name != nullptr) {
      /* DaveOS has gethostname but no sethostname yet. */
      std::println(stderr, "hostname: setting hostname is not supported");
      return 1;
    }
    char buf[256];
    if (gethostname(buf, sizeof(buf)) != 0) {
      std::println(stderr, "hostname: cannot get hostname");
      return 1;
    }
    buf[sizeof(buf) - 1] = '\0';
    std::string_view name = buf;
    if (opt.short_name) {
      auto dot = name.find('.');
      if (dot != std::string_view::npos) {
        name = name.substr(0, dot);
      }
    }
    std::println("{}", name);
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Hostname::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Hostname{}.run(*opt);
}
