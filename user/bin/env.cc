/*
 * /bin/env — set environment and run command, or print env.
 *
 *   env [-i] [NAME=VALUE]... [command [args...]]
 */
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

extern char** environ;

namespace {

class Env {
 public:
  struct Options {
    bool ignore_env = false;
    std::vector<std::pair<std::string, std::string>> sets;
    std::vector<std::string> cmd;
  };

  static void usage() {
    std::println(stderr, "usage: env [-i] [NAME=VALUE]... [command [args...]]");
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
      if (a == "-i" || a == "-") {
        o.ignore_env = true;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "env: invalid option '{}'", a);
        return std::nullopt;
      }
      break;
    }
    for (; i < argc; i++) {
      std::string_view a = argv[i];
      auto eq = a.find('=');
      if (eq != std::string_view::npos && eq > 0) {
        o.sets.emplace_back(std::string(a.substr(0, eq)),
                            std::string(a.substr(eq + 1)));
        continue;
      }
      break;
    }
    for (; i < argc; i++) {
      o.cmd.emplace_back(argv[i]);
    }
    return o;
  }

  int run(const Options& opt) const {
    if (opt.ignore_env) {
      /* Clear by nulling environ; putenv/setenv after. */
      static char* empty[] = {nullptr};
      environ = empty;
    }
    for (const auto& [k, v] : opt.sets) {
      if (setenv(k.c_str(), v.c_str(), 1) != 0) {
        std::println(stderr, "env: setenv failed");
        return 1;
      }
    }
    if (opt.cmd.empty()) {
      for (char** e = environ; e != nullptr && *e != nullptr; e++) {
        std::println("{}", *e);
      }
      return 0;
    }
    std::vector<char*> argv;
    for (auto& s : const_cast<std::vector<std::string>&>(opt.cmd)) {
      argv.push_back(s.data());
    }
    argv.push_back(nullptr);
    execvp(argv[0], argv.data());
    std::println(stderr, "env: {}: exec failed", argv[0]);
    return 127;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Env::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Env{}.run(*opt);
}
