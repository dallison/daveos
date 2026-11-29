/*
 * /bin/chmod — change file mode bits.
 *
 *   chmod [-Rcfhv] mode file...
 *
 * mode is an octal number (e.g. 755) or a symbolic mode
 * (e.g. u+x,g-w,a=r,ugo+X).
 *
 * -R  recurse into directories
 * -c  like -v but report only when a change is made
 * -f  suppress most error messages
 * -v  verbose
 * -h  affect symbolic links themselves (do not follow)
 */
#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>
#include <format>
#include <print>
#include <string>
#include <string_view>

#include "fs_util.h"

namespace {

bool g_recursive = false;
bool g_verbose = false;
bool g_changes = false;
bool g_silent = false;
bool g_no_deref = false;

void usage() {
  std::println(stderr, "usage: chmod [-Rcfhv] mode file...");
}

mode_t parse_octal_mode(const char* s) {
  char* end = nullptr;
  unsigned long v = std::strtoul(s, &end, 8);
  if (end == s || *end != '\0' || v > 07777ul) {
    return static_cast<mode_t>(-1);
  }
  return static_cast<mode_t>(v);
}

/* who: u/g/o/a bits selecting which permission triples to edit. */
struct Who {
  bool user = false;
  bool group = false;
  bool other = false;
};

Who parse_who(const char*& p) {
  Who w;
  bool any = false;
  for (;;) {
    switch (*p) {
      case 'u':
        w.user = true;
        any = true;
        break;
      case 'g':
        w.group = true;
        any = true;
        break;
      case 'o':
        w.other = true;
        any = true;
        break;
      case 'a':
        w.user = w.group = w.other = true;
        any = true;
        break;
      default:
        if (!any) {
          w.user = w.group = w.other = true; /* default: all */
        }
        return w;
    }
    ++p;
  }
}

mode_t who_mask(Who w) {
  mode_t m = 0;
  if (w.user) {
    m |= 0700;
  }
  if (w.group) {
    m |= 0070;
  }
  if (w.other) {
    m |= 0007;
  }
  return m;
}

/*
 * Apply one symbolic clause like "u+x" / "go-w" / "a=rwX" / "u=g".
 * Returns false on parse error. |mode| is permission bits only (07777).
 */
bool apply_clause(mode_t* mode, const char*& p, bool is_dir) {
  Who who = parse_who(p);
  char op = *p;
  if (op != '+' && op != '-' && op != '=') {
    return false;
  }
  ++p;

  mode_t bits = 0;
  mode_t mask = who_mask(who);

  if (*p == 'u' || *p == 'g' || *p == 'o') {
    /* Copy rwx from another triple: e.g. g=u */
    char copy_from = *p;
    ++p;
    mode_t src = 0;
    switch (copy_from) {
      case 'u':
        src = (*mode >> 6) & 7;
        break;
      case 'g':
        src = (*mode >> 3) & 7;
        break;
      case 'o':
        src = *mode & 7;
        break;
      default:
        return false;
    }
    if (who.user) {
      bits |= src << 6;
    }
    if (who.group) {
      bits |= src << 3;
    }
    if (who.other) {
      bits |= src;
    }
  } else {
    for (; *p != '\0' && *p != ','; ++p) {
      switch (*p) {
        case 'r':
          bits |= 0444;
          break;
        case 'w':
          bits |= 0222;
          break;
        case 'x':
          bits |= 0111;
          break;
        case 'X':
          if (is_dir || (*mode & 0111) != 0) {
            bits |= 0111;
          }
          break;
        case 's':
          if (who.user) {
            bits |= static_cast<mode_t>(04000);
          }
          if (who.group) {
            bits |= static_cast<mode_t>(02000);
          }
          break;
        case 't':
          bits |= static_cast<mode_t>(01000);
          break;
        default:
          return false;
      }
    }
    bits &= mask | static_cast<mode_t>(07000);
  }

  switch (op) {
    case '+':
      *mode |= bits;
      break;
    case '-':
      *mode &= ~bits;
      break;
    case '=':
      *mode = (*mode & ~mask) | (bits & (mask | static_cast<mode_t>(07000)));
      break;
  }
  return true;
}

bool apply_symbolic(mode_t* mode, const char* spec, bool is_dir) {
  const char* p = spec;
  while (*p != '\0') {
    if (!apply_clause(mode, p, is_dir)) {
      return false;
    }
    if (*p == ',') {
      ++p;
    } else if (*p != '\0') {
      return false;
    }
  }
  return true;
}

int do_chmod(const char* path, mode_t new_mode) {
  int rc = g_no_deref ? lchmod(path, new_mode) : chmod(path, new_mode);
  if (rc != 0) {
    if (!g_silent) {
      fsutil::fail("chmod", path);
    }
    return 1;
  }
  return 0;
}

int chmod_path(const char* path, const char* mode_spec, bool octal,
               mode_t octal_mode);

int chmod_dir_contents(const char* path, const char* mode_spec, bool octal,
                       mode_t octal_mode) {
  DIR* dir = opendir(path);
  if (dir == nullptr) {
    if (!g_silent) {
      fsutil::fail("chmod", path);
    }
    return 1;
  }
  int status = 0;
  for (;;) {
    errno = 0;
    struct dirent* dent = readdir(dir);
    if (dent == nullptr) {
      if (errno != 0 && !g_silent) {
        status = fsutil::fail("chmod", path);
      }
      break;
    }
    if (fsutil::is_dot_or_dotdot(dent->d_name)) {
      continue;
    }
    std::string child = fsutil::join_path(path, dent->d_name);
    status |= chmod_path(child.c_str(), mode_spec, octal, octal_mode);
  }
  closedir(dir);
  return status;
}

int chmod_path(const char* path, const char* mode_spec, bool octal,
               mode_t octal_mode) {
  struct stat st{};
  if ((g_no_deref ? lstat(path, &st) : stat(path, &st)) != 0) {
    if (!g_silent) {
      fsutil::fail("chmod", path);
    }
    return 1;
  }

  mode_t old_mode = st.st_mode & 07777;
  mode_t new_mode = old_mode;
  if (octal) {
    new_mode = octal_mode;
  } else if (!apply_symbolic(&new_mode, mode_spec, S_ISDIR(st.st_mode))) {
    std::println(stderr, "chmod: invalid mode: '{}'", mode_spec);
    return 1;
  }
  new_mode &= 07777;

  int status = 0;
  if (g_recursive && S_ISDIR(st.st_mode) &&
      !(g_no_deref && S_ISLNK(st.st_mode))) {
    status |= chmod_dir_contents(path, mode_spec, octal, octal_mode);
  }

  if (do_chmod(path, new_mode) != 0) {
    return 1;
  }

  bool changed = new_mode != old_mode;
  if ((g_verbose && !g_changes) || (g_changes && changed)) {
    if (changed) {
      fsutil::verbose(true, "chmod",
                      std::format("mode of '{}' changed from {:04o} to {:04o}",
                                  path, static_cast<unsigned>(old_mode),
                                  static_cast<unsigned>(new_mode)));
    } else if (g_verbose) {
      fsutil::verbose(true, "chmod",
                      std::format("mode of '{}' retained as {:04o}", path,
                                  static_cast<unsigned>(old_mode)));
    }
  }
  return status;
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
      if (std::strcmp(argv[argi], "--no-dereference") == 0) {
        g_no_deref = true;
        argi++;
        continue;
      }
      std::println(stderr, "chmod: unrecognized option '{}'", argv[argi]);
      usage();
      return 1;
    }
    /* A lone "-something" that looks like an octal/symbolic mode is MODE. */
    if (opt[0] >= '0' && opt[0] <= '7') {
      break;
    }
    if (opt[0] == 'u' || opt[0] == 'g' || opt[0] == 'o' || opt[0] == 'a' ||
        opt[0] == '+' || opt[0] == '-' || opt[0] == '=') {
      /* Could be a symbolic mode starting with -r / -w etc. Treat as MODE
       * only when it contains an operator after optional who letters. */
      const char* scan = opt;
      while (*scan == 'u' || *scan == 'g' || *scan == 'o' || *scan == 'a') {
        ++scan;
      }
      if (*scan == '+' || *scan == '-' || *scan == '=') {
        break;
      }
    }
    for (; *opt != '\0'; opt++) {
      switch (*opt) {
        case 'R':
          g_recursive = true;
          break;
        case 'c':
          g_changes = true;
          g_verbose = true;
          break;
        case 'f':
          g_silent = true;
          break;
        case 'v':
          g_verbose = true;
          break;
        case 'h':
          g_no_deref = true;
          break;
        default:
          std::println(stderr, "chmod: invalid option -- '{}'", *opt);
          usage();
          return 1;
      }
    }
    argi++;
  }

  if (argi + 1 >= argc) {
    usage();
    return 1;
  }

  const char* mode_spec = argv[argi++];
  mode_t octal_mode = parse_octal_mode(mode_spec);
  bool octal = octal_mode != static_cast<mode_t>(-1);
  if (!octal) {
    mode_t dummy = 0644;
    if (!apply_symbolic(&dummy, mode_spec, false)) {
      std::println(stderr, "chmod: invalid mode: '{}'", mode_spec);
      return 1;
    }
  }

  int status = 0;
  for (int i = argi; i < argc; i++) {
    status |= chmod_path(argv[i], mode_spec, octal, octal_mode);
  }
  return status != 0 ? 1 : 0;
}
