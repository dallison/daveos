/*
 * /bin/time — time a simple command.
 *
 *   time [-p] command [args...]
 */
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Time {
 public:
  struct Options {
    bool posix = false;
    std::vector<std::string> cmd;
  };

  static void usage() {
    std::println(stderr, "usage: time [-p] command [args...]");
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
      if (a == "-p") {
        o.posix = true;
        continue;
      }
      break;
    }
    for (; i < argc; i++) {
      o.cmd.emplace_back(argv[i]);
    }
    if (o.cmd.empty()) {
      usage();
      return std::nullopt;
    }
    return o;
  }

  static double timespec_diff(const timespec& a, const timespec& b) {
    return (static_cast<double>(b.tv_sec) - static_cast<double>(a.tv_sec)) +
           (static_cast<double>(b.tv_nsec) - static_cast<double>(a.tv_nsec)) /
               1e9;
  }

  int run(const Options& opt) const {
    std::vector<char*> argv;
    for (auto& s : const_cast<std::vector<std::string>&>(opt.cmd)) {
      argv.push_back(s.data());
    }
    argv.push_back(nullptr);

    timespec t0{};
    timespec t1{};
    (void)clock_gettime(CLOCK_MONOTONIC, &t0);
    pid_t pid = fork();
    if (pid < 0) {
      std::println(stderr, "time: fork failed");
      return 1;
    }
    if (pid == 0) {
      execvp(argv[0], argv.data());
      std::println(stderr, "time: {}: exec failed", argv[0]);
      _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) {
      return 1;
    }
    (void)clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed = timespec_diff(t0, t1);
    if (opt.posix) {
      std::println(stderr, "real {:.3f}", elapsed);
      std::println(stderr, "user {:.3f}", 0.0);
      std::println(stderr, "sys {:.3f}", 0.0);
    } else {
      std::println(stderr, "");
      std::println(stderr, "real\t{:.3f}s", elapsed);
      std::println(stderr, "user\t0.000s");
      std::println(stderr, "sys\t0.000s");
    }
    if (WIFEXITED(st)) {
      return WEXITSTATUS(st);
    }
    return 1;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Time::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Time{}.run(*opt);
}
