/*
 * /bin/su — run a shell as another user.
 *
 *   su [-] [-l] [-c command] [user]
 *
 * The default user is root. `-`, `-l`, and `--login` start a login shell:
 * a clean environment, the home directory, and argv[0] beginning with '-'.
 * Without those, the caller's environment is kept and only HOME, USER,
 * LOGNAME, and SHELL are replaced.
 *
 * Must be setuid-root. A caller whose real uid is 0 is not asked for a
 * password. Otherwise the target's /etc/shadow password is checked. An
 * empty field needs no password. A locked field ('*' or '!') is refused.
 * There is no wheel group and no PAM.
 */
#include <crypt.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <shadow.h>
#include <stdlib.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

namespace {

bool read_password(char* buf, size_t cap) {
  static const char prompt[] = "Password: ";
  (void)write(STDERR_FILENO, prompt, sizeof(prompt) - 1);
  size_t n = 0;
  for (;;) {
    char c = 0;
    ssize_t r = read(STDIN_FILENO, &c, 1);
    if (r < 0) {
      return false;
    }
    if (r == 0) {
      buf[n] = '\0';
      return n > 0;
    }
    if (c == '\r') {
      c = '\n';
    }
    if (c == '\n') {
      (void)write(STDERR_FILENO, "\n", 1);
      buf[n] = '\0';
      return true;
    }
    if (c == 0x04 && n == 0) {
      return false;
    }
    if (c == 0x7f || c == 0x08) {
      if (n > 0) {
        n--;
      }
      continue;
    }
    if (static_cast<unsigned char>(c) < 0x20 || n + 1 >= cap) {
      continue;
    }
    buf[n++] = c;
  }
}

/* Empty shadow password: allow. Locked ('*' or '!'): deny. */
bool password_ok(const char* user) {
  struct spwd* sp = getspnam(user);
  if (sp == nullptr) {
    return false;
  }
  const char* hash = sp->sp_pwdp != nullptr ? sp->sp_pwdp : "";
  if (hash[0] == '\0') {
    return true;
  }
  if (hash[0] == '*' || hash[0] == '!') {
    return false;
  }
  char pass[128];
  if (!read_password(pass, sizeof(pass))) {
    return false;
  }
  char* got = crypt(pass, hash);
  return got != nullptr && std::strcmp(got, hash) == 0;
}

bool member_of(const char* list, const char* user) {
  if (list == nullptr || user == nullptr || user[0] == '\0') {
    return false;
  }
  size_t n = std::strlen(user);
  const char* p = list;
  while (*p != '\0') {
    while (*p == ',') {
      p++;
    }
    const char* start = p;
    while (*p != '\0' && *p != ',') {
      p++;
    }
    if (static_cast<size_t>(p - start) == n &&
        std::memcmp(start, user, n) == 0) {
      return true;
    }
  }
  return false;
}

/* Primary group, plus every /etc/group line that names the user. */
int collect_groups(const char* user, gid_t primary, gid_t* out, int cap) {
  int n = 0;
  if (cap > 0) {
    out[n++] = primary;
  }
  int fd = open("/etc/group", O_RDONLY);
  if (fd < 0) {
    return n;
  }
  char line[256];
  size_t len = 0;
  for (;;) {
    char c = 0;
    ssize_t r = read(fd, &c, 1);
    if (r < 0) {
      break;
    }
    if (r != 0 && c != '\n') {
      if (len + 1 < sizeof(line)) {
        line[len++] = c;
      }
      continue;
    }
    line[len] = '\0';
    len = 0;
    if (line[0] != '\0' && line[0] != '#') {
      char* name = line;
      char* p = line;
      int field = 0;
      char* gid_text = nullptr;
      char* members = nullptr;
      while (*p != '\0') {
        if (*p == ':') {
          *p = '\0';
          field++;
          if (field == 2) {
            gid_text = p + 1;
          } else if (field == 3) {
            members = p + 1;
          }
        }
        p++;
      }
      (void)name;
      if (gid_text != nullptr && members != nullptr &&
          member_of(members, user)) {
        unsigned long gid = 0;
        for (const char* g = gid_text; *g >= '0' && *g <= '9'; g++) {
          gid = gid * 10u + static_cast<unsigned long>(*g - '0');
        }
        bool seen = false;
        for (int i = 0; i < n; i++) {
          if (out[i] == static_cast<gid_t>(gid)) {
            seen = true;
          }
        }
        if (!seen && n < cap) {
          out[n++] = static_cast<gid_t>(gid);
        }
      }
    }
    if (r == 0) {
      break;
    }
  }
  close(fd);
  return n;
}

void usage() {
  std::fputs("usage: su [-] [-l] [-c command] [user]\n", stderr);
}

}  // namespace

int main(int argc, char** argv) {
  bool login = false;
  const char* command = nullptr;
  const char* user = "root";
  for (int i = 1; i < argc; i++) {
    const char* a = argv[i];
    if (a == nullptr) {
      continue;
    }
    if (std::strcmp(a, "-") == 0 || std::strcmp(a, "-l") == 0 ||
        std::strcmp(a, "--login") == 0) {
      login = true;
      continue;
    }
    if (std::strcmp(a, "-c") == 0) {
      if (i + 1 >= argc || argv[i + 1] == nullptr) {
        usage();
        return 1;
      }
      command = argv[++i];
      continue;
    }
    if (a[0] == '-') {
      usage();
      return 1;
    }
    user = a;
  }

  if (geteuid() != 0) {
    std::fputs("su: must be setuid root\n", stderr);
    return 1;
  }

  struct passwd* pw = getpwnam(user);
  if (pw == nullptr || pw->pw_name == nullptr) {
    std::fprintf(stderr, "su: user %s does not exist\n", user);
    return 1;
  }

  char name[64];
  char home_path[128];
  char shell_path[96];
  std::snprintf(name, sizeof(name), "%s", pw->pw_name);
  std::snprintf(home_path, sizeof(home_path), "%s",
                pw->pw_dir != nullptr && pw->pw_dir[0] != '\0' ? pw->pw_dir
                                                               : "/");
  std::snprintf(shell_path, sizeof(shell_path), "%s",
                pw->pw_shell != nullptr && pw->pw_shell[0] != '\0'
                    ? pw->pw_shell
                    : "/bin/sh");
  uid_t uid = pw->pw_uid;
  gid_t gid = pw->pw_gid;

  if (getuid() != 0 && !password_ok(name)) {
    std::fputs("su: Authentication failure\n", stderr);
    return 1;
  }

  gid_t groups[32];
  int ng = collect_groups(name, gid, groups, 32);
  if (setgroups(ng, groups) != 0) {
    std::perror("su: setgroups");
    return 1;
  }
  if (setgid(gid) != 0 || setuid(uid) != 0) {
    std::perror("su: setuid");
    return 1;
  }

  const char* base = shell_path;
  for (const char* p = shell_path; *p != '\0'; p++) {
    if (*p == '/') {
      base = p + 1;
    }
  }

  if (login) {
    if (chdir(home_path) != 0 && chdir("/") != 0) {
      std::perror("su: chdir");
      return 1;
    }
    static char home_env[160];
    static char user_env[96];
    static char logname_env[96];
    static char shell_env[128];
    static char term_env[64];
    static char arg0[64];
    std::snprintf(home_env, sizeof(home_env), "HOME=%s", home_path);
    std::snprintf(user_env, sizeof(user_env), "USER=%s", name);
    std::snprintf(logname_env, sizeof(logname_env), "LOGNAME=%s", name);
    std::snprintf(shell_env, sizeof(shell_env), "SHELL=%s", shell_path);
    const char* path = uid == 0 ? "PATH=/sbin:/bin" : "PATH=/bin";
    const char* term = getenv("TERM");
    char* envp[8];
    int e = 0;
    envp[e++] = home_env;
    envp[e++] = user_env;
    envp[e++] = logname_env;
    envp[e++] = shell_env;
    envp[e++] = const_cast<char*>(path);
    if (term != nullptr && term[0] != '\0') {
      std::snprintf(term_env, sizeof(term_env), "TERM=%s", term);
      envp[e++] = term_env;
    }
    envp[e] = nullptr;
    std::snprintf(arg0, sizeof(arg0), "-%s", base);
    char* av[] = {arg0, nullptr};
    if (command != nullptr) {
      av[0] = const_cast<char*>(base);
      char* with_c[] = {const_cast<char*>(base), const_cast<char*>("-c"),
                        const_cast<char*>(command), nullptr};
      execve(shell_path, with_c, envp);
    } else {
      execve(shell_path, av, envp);
    }
    std::perror("su");
    return 127;
  }

  (void)setenv("HOME", home_path, 1);
  (void)setenv("USER", name, 1);
  (void)setenv("LOGNAME", name, 1);
  (void)setenv("SHELL", shell_path, 1);
  if (command != nullptr) {
    char* av[] = {const_cast<char*>(base), const_cast<char*>("-c"),
                  const_cast<char*>(command), nullptr};
    execv(shell_path, av);
  } else {
    char* av[] = {const_cast<char*>(base), nullptr};
    execv(shell_path, av);
  }
  std::perror("su");
  return 127;
}
