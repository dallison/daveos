/*
 * /bin/renice — alter the nice value of running processes.
 *
 *   renice PRIORITY [-p] PID...
 *   renice -n INCREMENT [-p] PID...
 *
 * PRIORITY is an absolute nice value (-20..19); -n adds INCREMENT to each
 * process's current value. Only PRIO_PROCESS (-p, the default) is supported.
 * Raising a process's priority (lowering nice) needs root.
 */
#include <sys/resource.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

#include "line_io.h"

namespace {

class Renice {
 public:
  struct Options {
    bool has_increment = false;
    long long increment = 0;
    long long priority = 0;
    std::vector<long long> pids;
  };

  static void usage() {
    std::println(stderr, "usage: renice PRIORITY [-p] PID...");
    std::println(stderr, "       renice -n INCREMENT [-p] PID...");
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    std::vector<std::string_view> positional;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-p") {
        continue; /* PRIO_PROCESS is the only kind supported */
      }
      if (a == "-n") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        auto v = binutil::parse_ll(argv[++i]);
        if (!v) {
          std::println(stderr, "renice: invalid increment '{}'", argv[i]);
          return std::nullopt;
        }
        o.has_increment = true;
        o.increment = *v;
        continue;
      }
      if (a.starts_with("-") && a.size() > 1 &&
          !(a[1] >= '0' && a[1] <= '9')) {
        std::println(stderr, "renice: unsupported option '{}'", a);
        usage();
        return std::nullopt;
      }
      positional.push_back(a);
    }

    size_t next = 0;
    if (!o.has_increment) {
      if (positional.empty()) {
        usage();
        return std::nullopt;
      }
      auto v = binutil::parse_ll(positional[0]);
      if (!v) {
        std::println(stderr, "renice: invalid priority '{}'", positional[0]);
        return std::nullopt;
      }
      o.priority = *v;
      next = 1;
    }
    if (positional.size() <= next) {
      usage();
      return std::nullopt;
    }
    for (size_t k = next; k < positional.size(); k++) {
      auto v = binutil::parse_ll(positional[k]);
      if (!v || *v < 0) {
        std::println(stderr, "renice: invalid process id '{}'", positional[k]);
        return std::nullopt;
      }
      o.pids.push_back(*v);
    }
    return o;
  }

  int run(const Options& opt) const {
    int status = 0;
    for (long long pid : opt.pids) {
      errno = 0;
      int old = getpriority(PRIO_PROCESS, static_cast<id_t>(pid));
      if (old == -1 && errno != 0) {
        std::println(stderr, "renice: {}: {}", pid, std::strerror(errno));
        status = 1;
        continue;
      }
      long long want =
          opt.has_increment ? old + opt.increment : opt.priority;
      if (setpriority(PRIO_PROCESS, static_cast<id_t>(pid),
                      static_cast<int>(want)) != 0) {
        std::println(stderr, "renice: {}: {}", pid, std::strerror(errno));
        status = 1;
        continue;
      }
      /* Report what the kernel applied: it clamps to -20..19. */
      int now = getpriority(PRIO_PROCESS, static_cast<id_t>(pid));
      std::println("{} (process ID) old priority {}, new priority {}", pid, old,
                   now);
    }
    return status;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Renice::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Renice{}.run(*opt);
}
