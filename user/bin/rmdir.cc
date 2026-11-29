/*
 * /bin/rmdir — remove empty directories.
 *
 *   rmdir [-pv] dir...
 *
 * -p  remove DIR and its empty ancestors
 * -v  print a message for each removed directory
 */
#include <errno.h>
#include <unistd.h>

#include <cstring>
#include <format>
#include <print>
#include <string>

#include "fs_util.h"

namespace {

bool g_parents = false;
bool g_verbose = false;

void usage() { std::println(stderr, "usage: rmdir [-pv] dir..."); }

int rmdir_one(const char* path) {
  if (::rmdir(path) != 0) {
    return fsutil::fail("rmdir", path);
  }
  fsutil::verbose(g_verbose, "rmdir",
                  std::format("removing directory, '{}'", path));
  return 0;
}

int rmdir_p(const char* path) {
  std::string cur = path;
  while (!cur.empty() && cur != "/" && cur != ".") {
    while (cur.size() > 1 && cur.back() == '/') {
      cur.pop_back();
    }
    if (rmdir_one(cur.c_str()) != 0) {
      /* -p stops at the first non-empty / missing parent (GNU-like). */
      return 1;
    }
    size_t slash = cur.rfind('/');
    if (slash == std::string::npos) {
      break;
    }
    if (slash == 0) {
      break;
    }
    cur.resize(slash);
  }
  return 0;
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
      std::println(stderr, "rmdir: unrecognized option '{}'", argv[argi]);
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
        case 'h':
          usage();
          return 0;
        default:
          std::println(stderr, "rmdir: invalid option -- '{}'", *opt);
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
    status |= g_parents ? rmdir_p(argv[i]) : rmdir_one(argv[i]);
  }
  return status != 0 ? 1 : 0;
}
