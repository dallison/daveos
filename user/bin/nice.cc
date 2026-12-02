/*
 * /bin/nice — run a program with modified scheduling priority.
 *
 *   nice [-n adjustment] command [args...]
 *
 * The adjustment (default 10) is added to the current nice value, which is
 * set with setpriority(PRIO_PROCESS) before the command execs. Without a
 * command, prints the current nice value. Lowering nice needs root.
 */
#include <sys/resource.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

#include "line_io.h"

namespace {

class Nice {
 public:
  struct Options {
    int adjustment = 10;
    std::vector<std::string> cmd;
  };

  static void usage() {
    std::println(stderr, "usage: nice [-n adjustment] command [args...]");
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    int i = 1;
    for (; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-n") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        auto v = binutil::parse_ll(argv[++i]);
        if (!v) {
          std::println(stderr, "nice: invalid adjustment");
          return std::nullopt;
        }
        o.adjustment = static_cast<int>(*v);
        continue;
      }
      if (a.size() > 2 && a[0] == '-' && a[1] == 'n') {
        auto v = binutil::parse_ll(a.substr(2));
        if (!v) {
          std::println(stderr, "nice: invalid adjustment");
          return std::nullopt;
        }
        o.adjustment = static_cast<int>(*v);
        continue;
      }
      if (a.size() >= 2 && a[0] == '-' &&
          ((a[1] >= '0' && a[1] <= '9') || a[1] == '+' || a[1] == '-')) {
        auto v = binutil::parse_ll(a.substr(1));
        if (!v) {
          std::println(stderr, "nice: invalid adjustment");
          return std::nullopt;
        }
        o.adjustment = static_cast<int>(*v);
        continue;
      }
      break;
    }
    for (; i < argc; i++) {
      o.cmd.emplace_back(argv[i]);
    }
    if (o.cmd.empty()) {
      /* No command: print the current nice value. */
      errno = 0;
      int cur = getpriority(PRIO_PROCESS, 0);
      if (cur == -1 && errno != 0) {
        std::println(stderr, "nice: cannot read niceness: {}",
                     std::strerror(errno));
        std::exit(1);
      }
      std::println("{}", cur);
      std::exit(0);
    }
    return o;
  }

  int run(const Options& opt) const {
    /* Adjust relative to the current nice value, as nice(1) does. The kernel
     * clamps the result to -20..19. */
    errno = 0;
    int cur = getpriority(PRIO_PROCESS, 0);
    if (cur == -1 && errno != 0) {
      std::println(stderr, "nice: cannot read niceness: {}",
                   std::strerror(errno));
      return 125;
    }
    if (setpriority(PRIO_PROCESS, 0, cur + opt.adjustment) != 0) {
      std::println(stderr, "nice: cannot set niceness: {}",
                   std::strerror(errno));
      return 125;
    }

    std::vector<char*> argv;
    for (auto& s : const_cast<std::vector<std::string>&>(opt.cmd)) {
      argv.push_back(s.data());
    }
    argv.push_back(nullptr);
    execvp(argv[0], argv.data());
    std::println(stderr, "nice: {}: exec failed", argv[0]);
    return 127;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Nice::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Nice{}.run(*opt);
}
