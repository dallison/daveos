/*
 * /bin/nohup — run a command immune to hangups.
 *
 *   nohup command [args...]
 *
 * Redirects stdout/stderr to nohup.out when they are ttys; ignores SIGHUP.
 */
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Nohup {
 public:
  struct Options {
    std::vector<std::string> cmd;
  };

  static void usage() {
    std::println(stderr, "usage: nohup command [args...]");
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    if (argc < 2) {
      usage();
      return std::nullopt;
    }
    if (std::strcmp(argv[1], "-h") == 0 ||
        std::strcmp(argv[1], "--help") == 0) {
      usage();
      std::exit(0);
    }
    for (int i = 1; i < argc; i++) {
      o.cmd.emplace_back(argv[i]);
    }
    return o;
  }

  int run(const Options& opt) const {
    (void)signal(SIGHUP, SIG_IGN);

    auto redirect = [](int fd, const char* path) {
      int out = open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);
      if (out < 0) {
        return false;
      }
      if (dup2(out, fd) < 0) {
        close(out);
        return false;
      }
      if (out != fd) {
        close(out);
      }
      return true;
    };

    if (isatty(1)) {
      if (!redirect(1, "nohup.out")) {
        std::println(stderr, "nohup: cannot open nohup.out");
        return 127;
      }
      std::println(stderr, "nohup: ignoring input and appending output to "
                           "'nohup.out'");
    }
    if (isatty(2)) {
      if (dup2(1, 2) < 0) {
        return 127;
      }
    }

    std::vector<char*> argv;
    for (auto& s : const_cast<std::vector<std::string>&>(opt.cmd)) {
      argv.push_back(s.data());
    }
    argv.push_back(nullptr);
    execvp(argv[0], argv.data());
    std::println(stderr, "nohup: {}: exec failed", argv[0]);
    return 127;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Nohup::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Nohup{}.run(*opt);
}
