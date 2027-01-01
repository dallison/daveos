/*
 * /bin/find — walk a file hierarchy.
 *
 *   find [path...] [expression]
 *
 * Expression primaries (subset):
 *   -name GLOB   -type [fdlcbp]   -maxdepth N
 *   -print       (default)        -exec CMD {} ; | +
 */
#include "line_io.h"

#include <dirent.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Find {
 public:
  enum class TypeFilter { Any, File, Dir, Link, Char, Block, Fifo };

  struct Exec {
    std::vector<std::string> argv;
    bool plus = false; /* {} + batches */
  };

  struct Options {
    std::vector<std::string> roots;
    std::string name_pat;
    bool has_name = false;
    TypeFilter type = TypeFilter::Any;
    int maxdepth = -1;
    bool do_print = true;
    std::vector<Exec> execs;
  };

  static void usage() {
    std::println(stderr,
                 "usage: find [path...] [-name GLOB] [-type t] [-maxdepth N] "
                 "[-print] [-exec CMD {} ;|+]");
  }

  static bool match_glob(std::string_view pat, std::string_view name) {
    /* Minimal glob: * and ? only. */
    size_t pi = 0;
    size_t ni = 0;
    size_t star_p = static_cast<size_t>(-1);
    size_t star_n = 0;
    while (ni < name.size()) {
      if (pi < pat.size() && (pat[pi] == '?' || pat[pi] == name[ni])) {
        pi++;
        ni++;
      } else if (pi < pat.size() && pat[pi] == '*') {
        star_p = pi++;
        star_n = ni;
      } else if (star_p != static_cast<size_t>(-1)) {
        pi = star_p + 1;
        ni = ++star_n;
      } else {
        return false;
      }
    }
    while (pi < pat.size() && pat[pi] == '*') {
      pi++;
    }
    return pi == pat.size();
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    int i = 1;
    while (i < argc && argv[i][0] != '-') {
      o.roots.emplace_back(argv[i++]);
    }
    if (o.roots.empty()) {
      o.roots.emplace_back(".");
    }
    while (i < argc) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-name") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        o.name_pat = argv[++i];
        o.has_name = true;
        i++;
        continue;
      }
      if (a == "-type") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        char t = argv[++i][0];
        switch (t) {
          case 'f':
            o.type = TypeFilter::File;
            break;
          case 'd':
            o.type = TypeFilter::Dir;
            break;
          case 'l':
            o.type = TypeFilter::Link;
            break;
          case 'c':
            o.type = TypeFilter::Char;
            break;
          case 'b':
            o.type = TypeFilter::Block;
            break;
          case 'p':
            o.type = TypeFilter::Fifo;
            break;
          default:
            std::println(stderr, "find: unknown type '{}'", t);
            return std::nullopt;
        }
        i++;
        continue;
      }
      if (a == "-maxdepth") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        auto v = binutil::parse_ll(argv[++i]);
        if (!v || *v < 0) {
          std::println(stderr, "find: invalid -maxdepth");
          return std::nullopt;
        }
        o.maxdepth = static_cast<int>(*v);
        i++;
        continue;
      }
      if (a == "-print") {
        o.do_print = true;
        i++;
        continue;
      }
      if (a == "-exec") {
        Exec e;
        i++;
        while (i < argc && std::strcmp(argv[i], ";") != 0 &&
               std::strcmp(argv[i], "+") != 0) {
          e.argv.emplace_back(argv[i++]);
        }
        if (i >= argc) {
          std::println(stderr, "find: -exec missing terminator");
          return std::nullopt;
        }
        e.plus = (std::strcmp(argv[i], "+") == 0);
        i++;
        if (e.argv.empty()) {
          std::println(stderr, "find: -exec needs a command");
          return std::nullopt;
        }
        o.execs.push_back(std::move(e));
        o.do_print = false;
        continue;
      }
      std::println(stderr, "find: unknown predicate '{}'", a);
      return std::nullopt;
    }
    return o;
  }

  static bool type_ok(TypeFilter f, mode_t mode) {
    switch (f) {
      case TypeFilter::Any:
        return true;
      case TypeFilter::File:
        return S_ISREG(mode);
      case TypeFilter::Dir:
        return S_ISDIR(mode);
      case TypeFilter::Link:
        return S_ISLNK(mode);
      case TypeFilter::Char:
        return S_ISCHR(mode);
      case TypeFilter::Block:
        return S_ISBLK(mode);
      case TypeFilter::Fifo:
        return S_ISFIFO(mode);
    }
    return false;
  }

  static int run_exec(const Exec& e, const std::string& path) {
    std::vector<std::string> args;
    args.reserve(e.argv.size());
    for (const auto& a : e.argv) {
      if (a == "{}") {
        args.push_back(path);
      } else {
        args.push_back(a);
      }
    }
    std::vector<char*> argv;
    for (auto& s : args) {
      argv.push_back(s.data());
    }
    argv.push_back(nullptr);
    pid_t pid = fork();
    if (pid < 0) {
      return 1;
    }
    if (pid == 0) {
      execvp(argv[0], argv.data());
      _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) {
      return 1;
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
  }

  static mode_t mode_of(unsigned char d_type) {
    switch (d_type) {
      case DT_REG:
        return S_IFREG;
      case DT_DIR:
        return S_IFDIR;
      case DT_LNK:
        return S_IFLNK;
      case DT_CHR:
        return S_IFCHR;
      case DT_BLK:
        return S_IFBLK;
      case DT_FIFO:
        return S_IFIFO;
      case DT_SOCK:
        return S_IFSOCK;
      default:
        return 0;
    }
  }

  /* |d_type| is what the directory said this is. Only the type is needed, so
   * lstat, which looks up every component of |path|, is for DT_UNKNOWN. */
  int walk(const Options& opt, const std::string& path, int depth,
           int* status, unsigned char d_type = DT_UNKNOWN) const {
    mode_t mode = mode_of(d_type);
    if (mode == 0) {
      struct stat st{};
      if (lstat(path.c_str(), &st) != 0) {
        std::println(stderr, "find: '{}': No such file", path);
        *status = 1;
        return 0;
      }
      mode = st.st_mode;
    }
    std::string_view base = path;
    auto slash = path.find_last_of('/');
    if (slash != std::string::npos) {
      base = std::string_view(path).substr(slash + 1);
    }
    bool match = true;
    if (opt.has_name && !match_glob(opt.name_pat, base)) {
      match = false;
    }
    if (!type_ok(opt.type, mode)) {
      match = false;
    }
    if (match) {
      if (opt.do_print) {
        std::println("{}", path);
      }
      for (const auto& e : opt.execs) {
        if (run_exec(e, path) != 0) {
          *status = 1;
        }
      }
    }
    if (!S_ISDIR(mode)) {
      return 0;
    }
    if (opt.maxdepth >= 0 && depth >= opt.maxdepth) {
      return 0;
    }
    DIR* d = opendir(path.c_str());
    if (d == nullptr) {
      std::println(stderr, "find: cannot open '{}'", path);
      *status = 1;
      return 0;
    }
    while (dirent* ent = readdir(d)) {
      if (binutil::is_dot_entry(ent->d_name)) {
        continue;
      }
      auto child = binutil::join_path(path, ent->d_name);
      walk(opt, child, depth + 1, status, ent->d_type);
    }
    closedir(d);
    return 0;
  }

  int run(const Options& opt) const {
    int status = 0;
    for (const auto& root : opt.roots) {
      walk(opt, root, 0, &status);
    }
    return status;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Find::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Find{}.run(*opt);
}
