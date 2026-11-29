/*
 * /bin/cp — copy files and directories.
 *
 *   cp [-finprv] source dest
 *   cp [-finprv] source... directory
 *
 * -f  if open fails on an existing dest, unlink and retry
 * -i  prompt before overwrite
 * -n  never overwrite
 * -p  preserve mode and modification time
 * -r/-R  copy directories recursively (symlinks copied as symlinks)
 * -v  explain what is being done
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <syscall.h>
#include <sys/stat.h>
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
bool g_no_clobber = false;
bool g_preserve = false;
bool g_recursive = false;
bool g_verbose = false;

void usage() {
  std::println(stderr, "usage: cp [-finprv] source dest");
  std::println(stderr, "       cp [-finprv] source... directory");
}

int set_mtime_ns(const char* path, int64_t ns) {
  return static_cast<int>(syscall(SYS_FS_SET_MODIFICATION_TIME, path, &ns));
}

int preserve_meta(const char* dest, const struct stat& src_st) {
  if (chmod(dest, src_st.st_mode & 07777) != 0) {
    return fsutil::fail("cp", dest);
  }
  int64_t ns = static_cast<int64_t>(src_st.st_mtime) * 1000000000LL +
               static_cast<int64_t>(src_st.st_mtime_nsec);
  if (set_mtime_ns(dest, ns) < 0) {
    /* Best-effort: some filesystems may not support mtime set. */
  }
  return 0;
}

int copy_regular(const char* src, const char* dest, const struct stat& src_st) {
  auto clash = fsutil::resolve_clash(dest, g_force, g_interactive, g_no_clobber,
                                     "cp");
  if (clash == fsutil::Clash::Skip) {
    return 0;
  }
  if (clash == fsutil::Clash::Error) {
    return 1;
  }

  int in = open(src, O_RDONLY);
  if (in < 0) {
    return fsutil::fail("cp", src);
  }

  mode_t mode = g_preserve ? (src_st.st_mode & 07777) : 0644;
  int out = open(dest, O_WRONLY | O_CREAT | O_TRUNC, mode);
  if (out < 0 && g_force && errno == EEXIST) {
    (void)unlink(dest);
    out = open(dest, O_WRONLY | O_CREAT | O_TRUNC, mode);
  }
  if (out < 0) {
    close(in);
    return fsutil::fail("cp", dest);
  }

  char buf[8192];
  int status = 0;
  for (;;) {
    ssize_t n = read(in, buf, sizeof(buf));
    if (n < 0) {
      status = fsutil::fail("cp", src);
      break;
    }
    if (n == 0) {
      break;
    }
    ssize_t off = 0;
    while (off < n) {
      ssize_t w = write(out, buf + off, static_cast<size_t>(n - off));
      if (w <= 0) {
        status = fsutil::fail("cp", dest);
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
  if (status != 0) {
    return status;
  }
  if (g_preserve) {
    (void)preserve_meta(dest, src_st);
  }
  fsutil::verbose(g_verbose, "cp", std::format("{} -> {}", src, dest));
  return 0;
}

int copy_symlink(const char* src, const char* dest) {
  char target[PATH_MAX];
  ssize_t n = readlink(src, target, sizeof(target) - 1);
  if (n < 0) {
    return fsutil::fail("cp", src);
  }
  target[n] = '\0';

  auto clash = fsutil::resolve_clash(dest, g_force, g_interactive, g_no_clobber,
                                     "cp");
  if (clash == fsutil::Clash::Skip) {
    return 0;
  }
  if (fsutil::path_exists(dest)) {
    if (unlink(dest) != 0 && rmdir(dest) != 0) {
      return fsutil::fail("cp", dest);
    }
  }
  if (symlink(target, dest) != 0) {
    return fsutil::fail("cp", dest);
  }
  fsutil::verbose(g_verbose, "cp", std::format("{} -> {}", src, dest));
  return 0;
}

int copy_path(const char* src, const char* dest);

int copy_dir(const char* src, const char* dest, const struct stat& src_st) {
  if (!g_recursive) {
    std::println(stderr, "cp: omitting directory '{}'", src);
    return 1;
  }

  if (!fsutil::path_exists(dest)) {
    if (mkdir(dest, 0755) != 0) {
      return fsutil::fail("cp", dest);
    }
    fsutil::verbose(g_verbose, "cp", std::format("{} -> {}", src, dest));
  } else if (!fsutil::is_dir(dest)) {
    std::println(stderr, "cp: '{}': not a directory", dest);
    return 1;
  }

  DIR* dir = opendir(src);
  if (dir == nullptr) {
    return fsutil::fail("cp", src);
  }
  int status = 0;
  for (;;) {
    errno = 0;
    struct dirent* dent = readdir(dir);
    if (dent == nullptr) {
      if (errno != 0) {
        status = fsutil::fail("cp", src);
      }
      break;
    }
    if (fsutil::is_dot_or_dotdot(dent->d_name)) {
      continue;
    }
    std::string child_src = fsutil::join_path(src, dent->d_name);
    std::string child_dst = fsutil::join_path(dest, dent->d_name);
    if (copy_path(child_src.c_str(), child_dst.c_str()) != 0) {
      status = 1;
    }
  }
  closedir(dir);
  if (status == 0 && g_preserve) {
    (void)preserve_meta(dest, src_st);
  }
  return status;
}

int copy_path(const char* src, const char* dest) {
  struct stat st{};
  if (lstat(src, &st) != 0) {
    return fsutil::fail("cp", src);
  }
  if (S_ISLNK(st.st_mode)) {
    if (g_recursive) {
      return copy_symlink(src, dest);
    }
    /* Non-recursive: follow the final symlink like GNU cp. */
    if (stat(src, &st) != 0) {
      return fsutil::fail("cp", src);
    }
  }
  if (S_ISDIR(st.st_mode)) {
    return copy_dir(src, dest, st);
  }
  if (S_ISREG(st.st_mode)) {
    return copy_regular(src, dest, st);
  }
  std::println(stderr, "cp: '{}': unsupported file type", src);
  return 1;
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
      std::println(stderr, "cp: unrecognized option '{}'", argv[argi]);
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
        case 'p':
          g_preserve = true;
          break;
        case 'r':
        case 'R':
          g_recursive = true;
          break;
        case 'v':
          g_verbose = true;
          break;
        case 'a':
          g_recursive = true;
          g_preserve = true;
          break;
        case 'h':
          usage();
          return 0;
        default:
          std::println(stderr, "cp: invalid option -- '{}'", *opt);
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
    return copy_path(src, dest_path.c_str());
  }

  if (!fsutil::is_dir(dest)) {
    std::println(stderr, "cp: target '{}' is not a directory", dest);
    return 1;
  }
  int status = 0;
  for (int i = argi; i < argc - 1; i++) {
    std::string dest_path =
        fsutil::join_path(dest, fsutil::base_name(argv[i]));
    status |= copy_path(argv[i], dest_path.c_str());
  }
  return status != 0 ? 1 : 0;
}
