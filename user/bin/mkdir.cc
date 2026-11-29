/*
 * /bin/mkdir — create directories.
 *
 *   mkdir [-pv] [-m mode] dir...
 *
 * -p  create parent directories as needed; no error if dir exists
 * -m  set mode (octal) on created directories (chmod after create)
 * -v  print a message for each created directory
 */
#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <vector>

#include "fs_util.h"

namespace {

bool g_parents = false;
bool g_verbose = false;
bool g_have_mode = false;
mode_t g_mode = 0755;

void usage() {
  std::println(stderr, "usage: mkdir [-pv] [-m mode] dir...");
}

mode_t parse_mode(const char* s) {
  char* end = nullptr;
  unsigned long v = std::strtoul(s, &end, 8);
  if (end == s || *end != '\0' || v > 07777) {
    return static_cast<mode_t>(-1);
  }
  return static_cast<mode_t>(v);
}

int mkdir_one(const char* path) {
  if (::mkdir(path, 0755) == 0) {
    if (g_have_mode && chmod(path, g_mode) != 0) {
      return fsutil::fail("mkdir", path);
    }
    fsutil::verbose(g_verbose, "mkdir",
                    std::format("created directory '{}'", path));
    return 0;
  }
  if (g_parents && errno == EEXIST && fsutil::is_dir(path)) {
    return 0;
  }
  return fsutil::fail("mkdir", path);
}

/* Create |path| and any missing parents (mkdir -p). */
int mkdir_p(const char* path) {
  if (path[0] == '\0' || (path[0] == '/' && path[1] == '\0') ||
      std::strcmp(path, ".") == 0) {
    return 0;
  }
  if (fsutil::path_exists(path)) {
    if (fsutil::is_dir(path)) {
      return 0;
    }
    errno = EEXIST;
    return fsutil::fail("mkdir", path);
  }

  std::string copy = path;
  /* Strip trailing slashes (except root). */
  while (copy.size() > 1 && copy.back() == '/') {
    copy.pop_back();
  }

  /* Create parents first. Use a separate NUL-terminated prefix so verbose
   * messages never embed a '\0' inside a sized std::string (println truncates). */
  for (size_t i = 1; i < copy.size(); i++) {
    if (copy[i] != '/') {
      continue;
    }
    std::string parent = copy.substr(0, i);
    if (!fsutil::path_exists(parent.c_str())) {
      if (::mkdir(parent.c_str(), 0755) != 0) {
        return fsutil::fail("mkdir", parent.c_str());
      }
      fsutil::verbose(g_verbose, "mkdir",
                      std::format("created directory '{}'", parent));
    } else if (!fsutil::is_dir(parent.c_str())) {
      errno = ENOTDIR;
      return fsutil::fail("mkdir", parent.c_str());
    }
  }
  return mkdir_one(copy.c_str());
}

}  // namespace

int main(int argc, char** argv) {
  int argi = 1;
  while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
    const char* opt = argv[argi] + 1;
    if (opt[0] == '-' && opt[1] == '\0') {
      argi++;
      break;
    }
    if (opt[0] == '-' && opt[1] != '\0') {
      if (std::strcmp(argv[argi], "--help") == 0) {
        usage();
        return 0;
      }
      std::println(stderr, "mkdir: unrecognized option '{}'", argv[argi]);
      usage();
      return 1;
    }
    for (; *opt != '\0'; opt++) {
      switch (*opt) {
        case 'p':
          g_parents = true;
          break;
        case 'v':
          g_verbose = true;
          break;
        case 'm':
          if (opt[1] != '\0') {
            mode_t m = parse_mode(opt + 1);
            if (m == static_cast<mode_t>(-1)) {
              std::println(stderr, "mkdir: invalid mode '{}'", opt + 1);
              return 1;
            }
            g_mode = m;
            g_have_mode = true;
            opt += std::strlen(opt) - 1;
          } else {
            if (argi + 1 >= argc) {
              std::println(stderr, "mkdir: option requires an argument -- m");
              return 1;
            }
            mode_t m = parse_mode(argv[++argi]);
            if (m == static_cast<mode_t>(-1)) {
              std::println(stderr, "mkdir: invalid mode '{}'", argv[argi]);
              return 1;
            }
            g_mode = m;
            g_have_mode = true;
          }
          break;
        case 'h':
          usage();
          return 0;
        default:
          std::println(stderr, "mkdir: invalid option -- '{}'", *opt);
          usage();
          return 1;
      }
    }
    argi++;
  }

  if (argi >= argc) {
    usage();
    return 1;
  }

  int status = 0;
  for (int i = argi; i < argc; i++) {
    status |= g_parents ? mkdir_p(argv[i]) : mkdir_one(argv[i]);
  }
  return status != 0 ? 1 : 0;
}
