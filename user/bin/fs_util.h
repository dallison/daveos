/*
 * Shared helpers for DaveOS file utilities (mkdir/rmdir/rm/cp/mv).
 * Header-only; include with -Iuser/bin.
 */
#pragma once

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <format>
#include <print>
#include <string>
#include <string_view>

namespace fsutil {

inline bool is_dot_or_dotdot(const char* name) {
  return name[0] == '.' &&
         (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'));
}

inline const char* base_name(const char* path) {
  const char* slash = std::strrchr(path, '/');
  if (slash == nullptr || slash[1] == '\0') {
    return path;
  }
  return slash + 1;
}

inline std::string join_path(std::string_view dir, const char* name) {
  if (dir.empty() || dir == ".") {
    return name;
  }
  if (dir.back() == '/') {
    return std::string(dir) + name;
  }
  return std::format("{}/{}", dir, name);
}

inline bool path_exists(const char* path) {
  struct stat st{};
  return lstat(path, &st) == 0;
}

inline bool is_dir(const char* path, bool follow = true) {
  struct stat st{};
  if ((follow ? stat(path, &st) : lstat(path, &st)) != 0) {
    return false;
  }
  return S_ISDIR(st.st_mode);
}

inline bool is_symlink(const char* path) {
  struct stat st{};
  return lstat(path, &st) == 0 && S_ISLNK(st.st_mode);
}

/* Prompt "overwrite PATH? " — true if the answer starts with y/Y. */
inline bool prompt_overwrite(const char* path) {
  std::print(stderr, "overwrite '{}'? ", path);
  char line[32];
  if (std::fgets(line, sizeof(line), stdin) == nullptr) {
    return false;
  }
  return line[0] == 'y' || line[0] == 'Y';
}

enum class Clash {
  Proceed,
  Skip,
  Error,
};

/* Decide what to do when |dest| already exists. */
inline Clash resolve_clash(const char* dest, bool force, bool interactive,
                           bool no_clobber, const char* prog) {
  if (!path_exists(dest)) {
    return Clash::Proceed;
  }
  if (no_clobber) {
    return Clash::Skip;
  }
  if (interactive && !force) {
    if (!prompt_overwrite(dest)) {
      return Clash::Skip;
    }
    return Clash::Proceed;
  }
  if (force || interactive) {
    return Clash::Proceed;
  }
  /* Default: overwrite without prompting (GNU cp/mv without -i). */
  (void)prog;
  return Clash::Proceed;
}

inline void verbose(bool on, const char* prog, std::string_view msg) {
  if (on) {
    std::println("{}: {}", prog, msg);
  }
}

inline int fail(const char* prog, const char* path) {
  std::string msg = std::format("{}: {}", prog, path);
  std::perror(msg.c_str());
  return 1;
}

}  // namespace fsutil
