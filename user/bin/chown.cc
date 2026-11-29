/*
 * /bin/chown — change file owner and group.
 *
 *   chown [-Rcfhv] owner[:group] file...
 *   chown [-Rcfhv] :group file...
 *
 * owner/group may be a name from passwd/group or a numeric id.
 * A missing owner (":group") or group ("owner" / "owner:") leaves that
 * id unchanged (POSIX -1).
 *
 * -R  recurse into directories
 * -c  report only when a change is made
 * -f  suppress most error messages
 * -v  verbose
 * -h  affect symbolic links themselves (do not follow)
 */
#include <dirent.h>
#include <errno.h>
#include <grp.h>
#include <pwd.h>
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

constexpr uid_t kLeaveUid = static_cast<uid_t>(-1);
constexpr gid_t kLeaveGid = static_cast<gid_t>(-1);

void usage() {
  std::println(stderr, "usage: chown [-Rcfhv] owner[:group] file...");
  std::println(stderr, "       chown [-Rcfhv] :group file...");
}

bool parse_id_token(const char* tok, bool is_uid, uid_t* uid_out,
                    gid_t* gid_out) {
  if (tok == nullptr || tok[0] == '\0') {
    return false;
  }
  char* end = nullptr;
  unsigned long v = std::strtoul(tok, &end, 10);
  if (end != tok && *end == '\0') {
    if (is_uid) {
      *uid_out = static_cast<uid_t>(v);
    } else {
      *gid_out = static_cast<gid_t>(v);
    }
    return true;
  }
  if (is_uid) {
    struct passwd* pw = getpwnam(tok);
    if (pw == nullptr) {
      return false;
    }
    *uid_out = pw->pw_uid;
    return true;
  }
  struct group* gr = getgrnam(tok);
  if (gr == nullptr) {
    return false;
  }
  *gid_out = gr->gr_gid;
  return true;
}

/*
 * Parse "user:group", "user:", "user", ":group".
 * Empty user or group means leave unchanged.
 */
bool parse_owner_spec(const char* spec, uid_t* uid, gid_t* gid) {
  *uid = kLeaveUid;
  *gid = kLeaveGid;
  if (spec == nullptr || spec[0] == '\0') {
    return false;
  }

  const char* colon = std::strchr(spec, ':');
  if (colon == nullptr) {
    colon = std::strchr(spec, '.'); /* BSD-style user.group */
  }

  if (colon == nullptr) {
    return parse_id_token(spec, true, uid, gid);
  }

  std::string user(spec, static_cast<size_t>(colon - spec));
  const char* group = colon + 1;

  if (!user.empty()) {
    if (!parse_id_token(user.c_str(), true, uid, gid)) {
      return false;
    }
  }
  if (group[0] != '\0') {
    if (!parse_id_token(group, false, uid, gid)) {
      return false;
    }
  }
  return *uid != kLeaveUid || *gid != kLeaveGid;
}

std::string format_owner(uid_t uid, gid_t gid) {
  std::string u;
  std::string g;
  if (uid == kLeaveUid) {
    u = "";
  } else if (struct passwd* pw = getpwuid(uid); pw != nullptr) {
    u = pw->pw_name;
  } else {
    u = std::format("{}", uid);
  }
  if (gid == kLeaveGid) {
    g = "";
  } else if (struct group* gr = getgrgid(gid); gr != nullptr) {
    g = gr->gr_name;
  } else {
    g = std::format("{}", gid);
  }
  if (g.empty()) {
    return u;
  }
  return std::format("{}:{}", u, g);
}

int do_chown(const char* path, uid_t uid, gid_t gid) {
  int rc = g_no_deref ? lchown(path, uid, gid) : chown(path, uid, gid);
  if (rc != 0) {
    if (!g_silent) {
      fsutil::fail("chown", path);
    }
    return 1;
  }
  return 0;
}

int chown_path(const char* path, uid_t uid, gid_t gid);

int chown_dir_contents(const char* path, uid_t uid, gid_t gid) {
  DIR* dir = opendir(path);
  if (dir == nullptr) {
    if (!g_silent) {
      fsutil::fail("chown", path);
    }
    return 1;
  }
  int status = 0;
  for (;;) {
    errno = 0;
    struct dirent* dent = readdir(dir);
    if (dent == nullptr) {
      if (errno != 0 && !g_silent) {
        status = fsutil::fail("chown", path);
      }
      break;
    }
    if (fsutil::is_dot_or_dotdot(dent->d_name)) {
      continue;
    }
    std::string child = fsutil::join_path(path, dent->d_name);
    status |= chown_path(child.c_str(), uid, gid);
  }
  closedir(dir);
  return status;
}

int chown_path(const char* path, uid_t uid, gid_t gid) {
  struct stat st{};
  if ((g_no_deref ? lstat(path, &st) : stat(path, &st)) != 0) {
    if (!g_silent) {
      fsutil::fail("chown", path);
    }
    return 1;
  }

  uid_t old_uid = st.st_uid;
  gid_t old_gid = st.st_gid;
  uid_t new_uid = uid == kLeaveUid ? old_uid : uid;
  gid_t new_gid = gid == kLeaveGid ? old_gid : gid;

  int status = 0;
  if (g_recursive && S_ISDIR(st.st_mode) &&
      !(g_no_deref && S_ISLNK(st.st_mode))) {
    status |= chown_dir_contents(path, uid, gid);
  }

  if (do_chown(path, uid, gid) != 0) {
    return 1;
  }

  bool changed = new_uid != old_uid || new_gid != old_gid;
  if ((g_verbose && !g_changes) || (g_changes && changed)) {
    if (changed) {
      fsutil::verbose(
          true, "chown",
          std::format("changed ownership of '{}' from {} to {}", path,
                      format_owner(old_uid, old_gid),
                      format_owner(new_uid, new_gid)));
    } else if (g_verbose) {
      fsutil::verbose(
          true, "chown",
          std::format("ownership of '{}' retained as {}", path,
                      format_owner(old_uid, old_gid)));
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
      std::println(stderr, "chown: unrecognized option '{}'", argv[argi]);
      usage();
      return 1;
    }
    /* OWNER spec may start with ':' — that is not an option. */
    if (opt[0] == ':') {
      break;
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
          std::println(stderr, "chown: invalid option -- '{}'", *opt);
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

  uid_t uid = kLeaveUid;
  gid_t gid = kLeaveGid;
  if (!parse_owner_spec(argv[argi], &uid, &gid)) {
    std::println(stderr, "chown: invalid user/group: '{}'", argv[argi]);
    return 1;
  }
  argi++;

  int status = 0;
  for (int i = argi; i < argc; i++) {
    status |= chown_path(argv[i], uid, gid);
  }
  return status != 0 ? 1 : 0;
}
