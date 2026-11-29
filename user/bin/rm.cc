/*
 * /bin/rm — remove files or directories.
 *
 *   rm [-firRv] file...
 *
 * -f  ignore missing files; never prompt
 * -i  prompt before each removal
 * -r/-R  remove directories and their contents recursively
 * -d  remove empty directories (like rmdir)
 * -v  explain what is being done
 */
#include <dirent.h>
#include <errno.h>
#include <unistd.h>

#include <cstring>
#include <format>
#include <print>
#include <string>
#include <vector>

#include "fs_util.h"

namespace {

bool g_force = false;
bool g_interactive = false;
bool g_recursive = false;
bool g_dir = false;
bool g_verbose = false;

void usage() { std::println(stderr, "usage: rm [-firRdv] file..."); }

bool confirm(const char* path, const char* kind) {
  if (!g_interactive || g_force) {
    return true;
  }
  std::print(stderr, "rm: remove {} '{}'? ", kind, path);
  char line[32];
  if (std::fgets(line, sizeof(line), stdin) == nullptr) {
    return false;
  }
  return line[0] == 'y' || line[0] == 'Y';
}

int rm_path(const char* path);

int rm_dir_contents(const char* path) {
  DIR* dir = opendir(path);
  if (dir == nullptr) {
    if (g_force && errno == ENOENT) {
      return 0;
    }
    return fsutil::fail("rm", path);
  }
  int status = 0;
  for (;;) {
    errno = 0;
    struct dirent* dent = readdir(dir);
    if (dent == nullptr) {
      if (errno != 0) {
        status = fsutil::fail("rm", path);
      }
      break;
    }
    if (fsutil::is_dot_or_dotdot(dent->d_name)) {
      continue;
    }
    std::string child = fsutil::join_path(path, dent->d_name);
    if (rm_path(child.c_str()) != 0) {
      status = 1;
    }
  }
  closedir(dir);
  return status;
}

int rm_path(const char* path) {
  struct stat st{};
  if (lstat(path, &st) != 0) {
    if (g_force && errno == ENOENT) {
      return 0;
    }
    return fsutil::fail("rm", path);
  }

  if (S_ISDIR(st.st_mode)) {
    if (!g_recursive && !g_dir) {
      std::println(stderr, "rm: '{}': is a directory", path);
      return 1;
    }
    if (g_recursive) {
      if (!confirm(path, "directory")) {
        return 0;
      }
      if (rm_dir_contents(path) != 0) {
        return 1;
      }
    } else if (!confirm(path, "directory")) {
      return 0;
    }
    if (::rmdir(path) != 0) {
      if (g_force && errno == ENOENT) {
        return 0;
      }
      return fsutil::fail("rm", path);
    }
    fsutil::verbose(g_verbose, "rm", path);
    return 0;
  }

  if (!confirm(path, S_ISLNK(st.st_mode) ? "symbolic link" : "regular file")) {
    return 0;
  }
  if (unlink(path) != 0) {
    if (g_force && errno == ENOENT) {
      return 0;
    }
    return fsutil::fail("rm", path);
  }
  fsutil::verbose(g_verbose, "rm", path);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  int argi = 1;
  while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
    const char* opt = argv[argi] + 1;
    if (opt[0] == '-' && opt[1] == '\0') {
      /* "-" alone is a filename */
      break;
    }
    if (opt[0] == '-' && opt[1] != '\0') {
      if (std::strcmp(argv[argi], "--") == 0) {
        argi++;
        break;
      }
      if (std::strcmp(argv[argi], "--help") == 0) {
        usage();
        return 0;
      }
      std::println(stderr, "rm: unrecognized option '{}'", argv[argi]);
      usage();
      return 1;
    }
    for (; *opt != '\0'; opt++) {
      switch (*opt) {
        case 'f':
          g_force = true;
          g_interactive = false;
          break;
        case 'i':
          g_interactive = true;
          break;
        case 'r':
        case 'R':
          g_recursive = true;
          break;
        case 'd':
          g_dir = true;
          break;
        case 'v':
          g_verbose = true;
          break;
        case 'h':
          usage();
          return 0;
        default:
          std::println(stderr, "rm: invalid option -- '{}'", *opt);
          usage();
          return 1;
      }
    }
    argi++;
  }

  if (argi >= argc) {
    if (g_force) {
      return 0;
    }
    usage();
    return 1;
  }

  int status = 0;
  for (int i = argi; i < argc; i++) {
    status |= rm_path(argv[i]);
  }
  return status != 0 ? 1 : 0;
}
