/*
 * /bin/mv — move (rename) files and directories.
 *
 *   mv [-finv] source dest
 *   mv [-finv] source... directory
 *
 * -f  do not prompt before overwrite
 * -i  prompt before overwrite
 * -n  do not overwrite an existing file
 * -v  explain what is being done
 *
 * Uses rename(2) when possible. If that fails (cross-device, or directory
 * rename not supported yet), falls back to recursive copy + remove.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>
#include <format>
#include <print>
#include <string>

#include "fs_util.h"

namespace {

bool g_force = false;
bool g_interactive = false;
bool g_no_clobber = false;
bool g_verbose = false;

void usage() {
  std::println(stderr, "usage: mv [-finv] source dest");
  std::println(stderr, "       mv [-finv] source... directory");
}

int copy_regular(const char* src, const char* dest) {
  struct stat st{};
  if (lstat(src, &st) != 0) {
    return fsutil::fail("mv", src);
  }
  int in = open(src, O_RDONLY);
  if (in < 0) {
    return fsutil::fail("mv", src);
  }
  int out = open(dest, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 07777);
  if (out < 0) {
    close(in);
    return fsutil::fail("mv", dest);
  }
  char buf[8192];
  int status = 0;
  for (;;) {
    ssize_t n = read(in, buf, sizeof(buf));
    if (n < 0) {
      status = fsutil::fail("mv", src);
      break;
    }
    if (n == 0) {
      break;
    }
    ssize_t off = 0;
    while (off < n) {
      ssize_t w = write(out, buf + off, static_cast<size_t>(n - off));
      if (w <= 0) {
        status = fsutil::fail("mv", dest);
        n = -1;
        break;
      }
      off += w;
    }
    if (n < 0) {
      break;
    }
  }
  close(in);
  close(out);
  if (status == 0) {
    (void)chmod(dest, st.st_mode & 07777);
  }
  return status;
}

int copy_tree(const char* src, const char* dest);

int copy_dir(const char* src, const char* dest) {
  struct stat st{};
  if (lstat(src, &st) != 0) {
    return fsutil::fail("mv", src);
  }
  if (mkdir(dest, st.st_mode & 07777) != 0 && errno != EEXIST) {
    return fsutil::fail("mv", dest);
  }
  DIR* dir = opendir(src);
  if (dir == nullptr) {
    return fsutil::fail("mv", src);
  }
  int status = 0;
  for (;;) {
    errno = 0;
    struct dirent* dent = readdir(dir);
    if (dent == nullptr) {
      if (errno != 0) {
        status = fsutil::fail("mv", src);
      }
      break;
    }
    if (fsutil::is_dot_or_dotdot(dent->d_name)) {
      continue;
    }
    std::string s = fsutil::join_path(src, dent->d_name);
    std::string d = fsutil::join_path(dest, dent->d_name);
    if (copy_tree(s.c_str(), d.c_str()) != 0) {
      status = 1;
    }
  }
  closedir(dir);
  if (status == 0) {
    (void)chmod(dest, st.st_mode & 07777);
  }
  return status;
}

int copy_tree(const char* src, const char* dest) {
  struct stat st{};
  if (lstat(src, &st) != 0) {
    return fsutil::fail("mv", src);
  }
  if (S_ISLNK(st.st_mode)) {
    char target[PATH_MAX];
    ssize_t n = readlink(src, target, sizeof(target) - 1);
    if (n < 0) {
      return fsutil::fail("mv", src);
    }
    target[n] = '\0';
    if (fsutil::path_exists(dest)) {
      (void)unlink(dest);
    }
    if (symlink(target, dest) != 0) {
      return fsutil::fail("mv", dest);
    }
    return 0;
  }
  if (S_ISDIR(st.st_mode)) {
    return copy_dir(src, dest);
  }
  if (S_ISREG(st.st_mode)) {
    return copy_regular(src, dest);
  }
  std::println(stderr, "mv: '{}': unsupported file type", src);
  return 1;
}

int rm_tree(const char* path) {
  struct stat st{};
  if (lstat(path, &st) != 0) {
    return fsutil::fail("mv", path);
  }
  if (S_ISDIR(st.st_mode)) {
    DIR* dir = opendir(path);
    if (dir == nullptr) {
      return fsutil::fail("mv", path);
    }
    int status = 0;
    for (;;) {
      errno = 0;
      struct dirent* dent = readdir(dir);
      if (dent == nullptr) {
        if (errno != 0) {
          status = fsutil::fail("mv", path);
        }
        break;
      }
      if (fsutil::is_dot_or_dotdot(dent->d_name)) {
        continue;
      }
      std::string child = fsutil::join_path(path, dent->d_name);
      if (rm_tree(child.c_str()) != 0) {
        status = 1;
      }
    }
    closedir(dir);
    if (status != 0) {
      return status;
    }
    if (rmdir(path) != 0) {
      return fsutil::fail("mv", path);
    }
    return 0;
  }
  if (unlink(path) != 0) {
    return fsutil::fail("mv", path);
  }
  return 0;
}

int move_one(const char* src, const char* dest) {
  struct stat src_st{};
  if (lstat(src, &src_st) != 0) {
    return fsutil::fail("mv", src);
  }

  auto clash = fsutil::resolve_clash(dest, g_force, g_interactive, g_no_clobber,
                                     "mv");
  if (clash == fsutil::Clash::Skip) {
    return 0;
  }

  if (rename(src, dest) == 0) {
    fsutil::verbose(g_verbose, "mv", std::format("{} -> {}", src, dest));
    return 0;
  }

  /* DaveOS davefs cannot rename directories yet (syscall errno collapses to
   * EPERM). Also fall back on EXDEV / EINVAL. For directories, always copy+rm. */
  int saved = errno;
  bool try_copy = S_ISDIR(src_st.st_mode) || saved == EXDEV ||
                  saved == EINVAL || saved == EPERM;
  if (!try_copy) {
    errno = saved;
    return fsutil::fail("mv", src);
  }

  if (fsutil::path_exists(dest)) {
    if (fsutil::is_dir(dest, /*follow=*/false)) {
      if (rm_tree(dest) != 0) {
        return 1;
      }
    } else if (unlink(dest) != 0) {
      return fsutil::fail("mv", dest);
    }
  }

  if (copy_tree(src, dest) != 0) {
    return 1;
  }
  if (rm_tree(src) != 0) {
    return 1;
  }
  fsutil::verbose(g_verbose, "mv", std::format("{} -> {}", src, dest));
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  int argi = 1;
  while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
    const char* opt = argv[argi] + 1;
    if (opt[0] == '-' && opt[1] == '\0') {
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
      std::println(stderr, "mv: unrecognized option '{}'", argv[argi]);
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
          g_no_clobber = false;
          break;
        case 'n':
          g_no_clobber = true;
          g_interactive = false;
          break;
        case 'v':
          g_verbose = true;
          break;
        case 'h':
          usage();
          return 0;
        default:
          std::println(stderr, "mv: invalid option -- '{}'", *opt);
          usage();
          return 1;
      }
    }
    argi++;
  }

  int n = argc - argi;
  if (n < 2) {
    usage();
    return 1;
  }

  const char* dest = argv[argc - 1];
  if (n == 2) {
    const char* src = argv[argi];
    std::string dest_path = dest;
    if (fsutil::is_dir(dest)) {
      dest_path = fsutil::join_path(dest, fsutil::base_name(src));
    }
    return move_one(src, dest_path.c_str());
  }

  if (!fsutil::is_dir(dest)) {
    std::println(stderr, "mv: target '{}' is not a directory", dest);
    return 1;
  }
  int status = 0;
  for (int i = argi; i < argc - 1; i++) {
    std::string dest_path =
        fsutil::join_path(dest, fsutil::base_name(argv[i]));
    status |= move_one(argv[i], dest_path.c_str());
  }
  return status != 0 ? 1 : 0;
}
