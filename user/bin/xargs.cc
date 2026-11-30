/*
 * /bin/xargs — build and execute command lines from stdin.
 *
 *   xargs [-n max] [-I repl] [command [args...]]
 */
#include "line_io.h"

#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Xargs {
 public:
  struct Options {
    size_t max_args = 0; /* 0 = unlimited batch */
    std::string replace;
    std::vector<std::string> cmd; /* default: echo */
  };

  static void usage() {
    std::println(stderr, "usage: xargs [-n max] [-I repl] [command [args...]]");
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
        auto v = binutil::parse_ull(argv[++i]);
        if (!v || *v == 0) {
          std::println(stderr, "xargs: invalid -n");
          return std::nullopt;
        }
        o.max_args = static_cast<size_t>(*v);
        continue;
      }
      if (a == "-I") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        o.replace = argv[++i];
        o.max_args = 1;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "xargs: invalid option '{}'", a);
        return std::nullopt;
      }
      break;
    }
    for (; i < argc; i++) {
      o.cmd.emplace_back(argv[i]);
    }
    if (o.cmd.empty()) {
      o.cmd.emplace_back("echo");
    }
    return o;
  }

  static int run_cmd(const std::vector<std::string>& args) {
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& s : args) {
      argv.push_back(const_cast<char*>(s.c_str()));
    }
    argv.push_back(nullptr);
    pid_t pid = fork();
    if (pid < 0) {
      std::println(stderr, "xargs: fork failed");
      return 1;
    }
    if (pid == 0) {
      execvp(argv[0], argv.data());
      std::println(stderr, "xargs: {}: exec failed", argv[0]);
      _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) {
      return 1;
    }
    if (WIFEXITED(st)) {
      return WEXITSTATUS(st);
    }
    return 1;
  }

  int run(const Options& opt) const {
    binutil::LineReader r(0);
    std::vector<std::string> batch;
    int status = 0;

    auto flush = [&]() -> int {
      if (batch.empty()) {
        return 0;
      }
      std::vector<std::string> args = opt.cmd;
      if (!opt.replace.empty()) {
        for (auto& a : args) {
          std::string out;
          std::string_view view = a;
          while (!view.empty()) {
            auto pos = view.find(opt.replace);
            if (pos == std::string_view::npos) {
              out.append(view);
              break;
            }
            out.append(view.substr(0, pos));
            out.append(batch[0]);
            view.remove_prefix(pos + opt.replace.size());
          }
          a = std::move(out);
        }
      } else {
        args.insert(args.end(), batch.begin(), batch.end());
      }
      batch.clear();
      return run_cmd(args);
    };

    while (true) {
      auto line = r.next();
      if (!line) {
        return 1;
      }
      if (!line->has_value()) {
        break;
      }
      std::string_view s = **line;
      if (opt.replace.empty()) {
        /* Whitespace-split tokens. */
        size_t i = 0;
        while (i < s.size()) {
          while (i < s.size() &&
                 (s[i] == ' ' || s[i] == '\t' || s[i] == '\n')) {
            i++;
          }
          if (i >= s.size()) {
            break;
          }
          size_t j = i;
          while (j < s.size() && s[j] != ' ' && s[j] != '\t' &&
                 s[j] != '\n') {
            j++;
          }
          batch.emplace_back(s.substr(i, j - i));
          i = j;
          if (opt.max_args != 0 && batch.size() >= opt.max_args) {
            int rc = flush();
            if (rc != 0) {
              status = rc;
            }
          }
        }
      } else {
        batch.emplace_back(**line);
        int rc = flush();
        if (rc != 0) {
          status = rc;
        }
      }
    }
    int rc = flush();
    if (rc != 0) {
      status = rc;
    }
    return status;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Xargs::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Xargs{}.run(*opt);
}
