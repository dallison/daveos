/*
 * /bin/which — locate a command in PATH.
 *
 *   which [-a] COMMAND...
 */
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Which {
 public:
  struct Options {
    bool all = false;
    std::vector<const char*> cmds;
  };

  static void usage() { std::println(stderr, "usage: which [-a] COMMAND..."); }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-a") {
        o.all = true;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "which: invalid option '{}'", a);
        return std::nullopt;
      }
      o.cmds.push_back(argv[i]);
    }
    if (o.cmds.empty()) {
      usage();
      return std::nullopt;
    }
    return o;
  }

  static bool is_executable(const char* path) {
    struct stat st{};
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
      return false;
    }
    return access(path, X_OK) == 0;
  }

  int run(const Options& opt) const {
    const char* path_env = getenv("PATH");
    std::string path = path_env != nullptr ? path_env : "/bin:/usr/bin";
    int status = 0;
    for (const char* cmd : opt.cmds) {
      if (std::strchr(cmd, '/') != nullptr) {
        if (is_executable(cmd)) {
          std::println("{}", cmd);
        } else {
          status = 1;
        }
        continue;
      }
      bool found = false;
      std::string_view rest = path;
      while (!rest.empty()) {
        auto colon = rest.find(':');
        std::string_view dir =
            colon == std::string_view::npos ? rest : rest.substr(0, colon);
        if (colon == std::string_view::npos) {
          rest = {};
        } else {
          rest.remove_prefix(colon + 1);
        }
        std::string candidate;
        if (dir.empty()) {
          candidate = cmd;
        } else if (dir.back() == '/') {
          candidate = std::string(dir) + cmd;
        } else {
          candidate = std::string(dir) + "/" + cmd;
        }
        if (is_executable(candidate.c_str())) {
          std::println("{}", candidate);
          found = true;
          if (!opt.all) {
            break;
          }
        }
      }
      if (!found) {
        status = 1;
      }
    }
    return status;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Which::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Which{}.run(*opt);
}
