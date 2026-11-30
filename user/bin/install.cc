/*
 * /bin/install — copy files and set attributes.
 *
 *   install [-d] [-m MODE] [-D] SRC... DEST
 *   install -d [-m MODE] DIR...
 */
#include "fs_util.h"
#include "line_io.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Install {
 public:
  struct Options {
    bool dirs = false;
    bool create_leading = false;
    mode_t mode = 0755;
    std::vector<const char*> args;
  };

  static void usage() {
    std::println(stderr, "usage: install [-dD] [-m MODE] SRC... DEST");
    std::println(stderr, "       install -d [-m MODE] DIR...");
  }

  static std::optional<mode_t> parse_mode(std::string_view s) {
    auto v = binutil::parse_ull(s);
    if (!v) {
      return std::nullopt;
    }
    /* Accept octal digits only when looking like octal. */
    mode_t m = 0;
    for (char c : s) {
      if (c < '0' || c > '7') {
        return std::nullopt;
      }
      m = (m << 3) | static_cast<mode_t>(c - '0');
    }
    return m;
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-d") {
        o.dirs = true;
        continue;
      }
      if (a == "-D") {
        o.create_leading = true;
        continue;
      }
      if (a == "-m") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        auto m = parse_mode(argv[++i]);
        if (!m) {
          std::println(stderr, "install: invalid mode");
          return std::nullopt;
        }
        o.mode = *m;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "install: invalid option '{}'", a);
        return std::nullopt;
      }
      o.args.push_back(argv[i]);
    }
    if (o.args.empty()) {
      usage();
      return std::nullopt;
    }
    return o;
  }

  static int mkdir_p(const char* path, mode_t mode) {
    std::string p = path;
    if (p.empty()) {
      return 0;
    }
    for (size_t i = 1; i < p.size(); i++) {
      if (p[i] != '/') {
        continue;
      }
      p[i] = '\0';
      if (!fsutil::is_dir(p.c_str()) && ::mkdir(p.c_str(), mode) != 0 &&
          !fsutil::is_dir(p.c_str())) {
        return 1;
      }
      p[i] = '/';
    }
    if (!fsutil::is_dir(p.c_str()) && ::mkdir(p.c_str(), mode) != 0 &&
        !fsutil::is_dir(p.c_str())) {
      return 1;
    }
    return 0;
  }

  static int copy_file(const char* src, const char* dest, mode_t mode) {
    int in = open(src, O_RDONLY);
    if (in < 0) {
      std::println(stderr, "install: cannot open '{}'", src);
      return 1;
    }
    int out = open(dest, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (out < 0) {
      close(in);
      std::println(stderr, "install: cannot create '{}'", dest);
      return 1;
    }
    char buf[4096];
    for (;;) {
      ssize_t n = ::read(in, buf, sizeof(buf));
      if (n < 0) {
        close(in);
        close(out);
        return 1;
      }
      if (n == 0) {
        break;
      }
      if (!binutil::write_all(out, std::string_view(buf, static_cast<size_t>(n)))) {
        close(in);
        close(out);
        return 1;
      }
    }
    close(in);
    close(out);
    (void)chmod(dest, mode);
    return 0;
  }

  int run(const Options& opt) const {
    if (opt.dirs) {
      int status = 0;
      for (const char* dir : opt.args) {
        if (mkdir_p(dir, opt.mode) != 0) {
          std::println(stderr, "install: cannot create directory '{}'", dir);
          status = 1;
        } else {
          (void)chmod(dir, opt.mode);
        }
      }
      return status;
    }
    if (opt.args.size() < 2) {
      usage();
      return 1;
    }
    const char* dest = opt.args.back();
    std::vector<const char*> srcs(opt.args.begin(), opt.args.end() - 1);
    if (srcs.size() > 1 || fsutil::is_dir(dest)) {
      if (!fsutil::is_dir(dest)) {
        std::println(stderr, "install: target '{}' is not a directory", dest);
        return 1;
      }
      int status = 0;
      for (const char* src : srcs) {
        auto target = fsutil::join_path(dest, fsutil::base_name(src));
        if (copy_file(src, target.c_str(), opt.mode) != 0) {
          status = 1;
        }
      }
      return status;
    }
    if (opt.create_leading) {
      std::string d = dest;
      auto slash = d.find_last_of('/');
      if (slash != std::string::npos && slash > 0) {
        d.resize(slash);
        if (mkdir_p(d.c_str(), 0755) != 0) {
          std::println(stderr, "install: cannot create leading dirs");
          return 1;
        }
      }
    }
    return copy_file(srcs[0], dest, opt.mode);
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Install::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Install{}.run(*opt);
}
