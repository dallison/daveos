/*
 * /bin/timeout — run a command with a time limit.
 *
 *   timeout [-s SIGNAL] DURATION command [args...]
 *
 * DURATION may use s/m/h suffixes. Uses poll() for the timer and kill()
 * when the child outlives the deadline.
 */
#include "line_io.h"

#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Timeout {
 public:
  struct Options {
    int signal = SIGTERM;
    long long duration_ms = 0;
    std::vector<std::string> cmd;
  };

  static void usage() {
    std::println(stderr,
                 "usage: timeout [-s SIGNAL] DURATION command [args...]");
  }

  static std::optional<int> parse_signal(std::string_view s) {
    if (s == "TERM" || s == "SIGTERM" || s == "15") {
      return SIGTERM;
    }
    if (s == "KILL" || s == "SIGKILL" || s == "9") {
      return SIGKILL;
    }
    if (s == "INT" || s == "SIGINT" || s == "2") {
      return SIGINT;
    }
    if (s == "HUP" || s == "SIGHUP" || s == "1") {
      return SIGHUP;
    }
    auto v = binutil::parse_ll(s);
    if (!v || *v <= 0) {
      return std::nullopt;
    }
    return static_cast<int>(*v);
  }

  static std::optional<long long> parse_duration_ms(std::string_view s) {
    if (s.empty()) {
      return std::nullopt;
    }
    char unit = 's';
    char last = s.back();
    if (last == 's' || last == 'm' || last == 'h' || last == 'd') {
      unit = last;
      s.remove_suffix(1);
    }
    double v = 0;
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || ptr != s.data() + s.size() || v < 0) {
      return std::nullopt;
    }
    double scale = 1.0;
    switch (unit) {
      case 'm':
        scale = 60.0;
        break;
      case 'h':
        scale = 3600.0;
        break;
      case 'd':
        scale = 86400.0;
        break;
      default:
        break;
    }
    return static_cast<long long>(v * scale * 1000.0 + 0.5);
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
      if (a == "-s") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        auto sig = parse_signal(argv[++i]);
        if (!sig) {
          std::println(stderr, "timeout: invalid signal");
          return std::nullopt;
        }
        o.signal = *sig;
        continue;
      }
      break;
    }
    if (i >= argc) {
      usage();
      return std::nullopt;
    }
    auto dur = parse_duration_ms(argv[i++]);
    if (!dur) {
      std::println(stderr, "timeout: invalid duration");
      return std::nullopt;
    }
    o.duration_ms = *dur;
    for (; i < argc; i++) {
      o.cmd.emplace_back(argv[i]);
    }
    if (o.cmd.empty()) {
      usage();
      return std::nullopt;
    }
    return o;
  }

  int run(const Options& opt) const {
    std::vector<char*> argv;
    for (auto& s : const_cast<std::vector<std::string>&>(opt.cmd)) {
      argv.push_back(s.data());
    }
    argv.push_back(nullptr);

    pid_t pid = fork();
    if (pid < 0) {
      std::println(stderr, "timeout: fork failed");
      return 1;
    }
    if (pid == 0) {
      execvp(argv[0], argv.data());
      std::println(stderr, "timeout: {}: exec failed", argv[0]);
      _exit(127);
    }

    long long left = opt.duration_ms;
    for (;;) {
      int st = 0;
      pid_t r = waitpid(pid, &st, WNOHANG);
      if (r == pid) {
        if (WIFEXITED(st)) {
          return WEXITSTATUS(st);
        }
        return 1;
      }
      if (r < 0) {
        return 1;
      }
      if (left <= 0) {
        (void)kill(pid, opt.signal);
        /* Brief grace, then SIGKILL. */
        (void)::poll(nullptr, 0, 1000);
        r = waitpid(pid, &st, WNOHANG);
        if (r == 0) {
          (void)kill(pid, SIGKILL);
          (void)waitpid(pid, &st, 0);
        }
        return 124;
      }
      int chunk = left > 100 ? 100 : static_cast<int>(left);
      (void)::poll(nullptr, 0, chunk);
      left -= chunk;
    }
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Timeout::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Timeout{}.run(*opt);
}
