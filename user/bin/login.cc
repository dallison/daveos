/*
 * /sbin/login — authenticate against /etc/shadow and start a user shell.
 *
 * Usage: login [-f] [username]
 *   -f  skip password check (getty / trusted callers only)
 *
 * Empty shadow password field ⇒ no password required.
 */
#include <crypt.h>
#include <fcntl.h>
#include <pwd.h>
#include <shadow.h>
#include <stdlib.h>
#include <termios.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

bool term_name_ok(const char* s) {
  if (s == nullptr || s[0] == '\0') {
    return false;
  }
  size_t n = 0;
  for (; s[n] != '\0'; n++) {
    unsigned char c = static_cast<unsigned char>(s[n]);
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                    c == '+' || c == '-';
    if (!ok) {
      return false;
    }
  }
  return n < 32;
}

/* QEMU launchers pass the host terminal as daveos.term= on the cmdline. */
const char* boot_term() {
  static char term[32];
  int fd = open("/proc/cmdline", O_RDONLY);
  if (fd < 0) {
    return nullptr;
  }
  char buf[512];
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) {
    return nullptr;
  }
  buf[n] = '\0';
  const char* key = "daveos.term=";
  const char* p = std::strstr(buf, key);
  if (p == nullptr) {
    return nullptr;
  }
  if (p != buf && p[-1] != ' ' && p[-1] != '\t') {
    return nullptr;
  }
  p += std::strlen(key);
  size_t i = 0;
  while (p[i] != '\0' && p[i] != ' ' && p[i] != '\t' && p[i] != '\n' &&
         i + 1 < sizeof(term)) {
    term[i] = p[i];
    i++;
  }
  term[i] = '\0';
  if (!term_name_ok(term)) {
    return nullptr;
  }
  return term;
}

/* ConsoleDevice has no line-discipline echo; mirror /bin/sh. */
bool read_line(const char* prompt, char* buf, size_t cap, bool echo) {
  if (prompt != nullptr && prompt[0] != '\0') {
    (void)write(STDOUT_FILENO, prompt, std::strlen(prompt));
  }
  size_t n = 0;
  for (;;) {
    char c = 0;
    ssize_t r = read(STDIN_FILENO, &c, 1);
    if (r < 0) {
      return false;
    }
    if (r == 0) {
      return n > 0;
    }
    if (c == '\r') {
      c = '\n';
    }
    if (c == '\n') {
      (void)write(STDOUT_FILENO, "\n", 1);
      buf[n] = '\0';
      return true;
    }
    if (c == 0x04 && n == 0) {
      return false;
    }
    if (c == 0x7f || c == 0x08) {
      if (n > 0) {
        n--;
        if (echo) {
          (void)write(STDOUT_FILENO, "\b \b", 3);
        }
      }
      continue;
    }
    if (static_cast<unsigned char>(c) < 0x20) {
      continue;
    }
    if (n + 1 >= cap) {
      continue;
    }
    buf[n++] = c;
    if (echo) {
      (void)write(STDOUT_FILENO, &c, 1);
    }
  }
}

bool password_ok(const char* user, const char* pass) {
  struct spwd* sp = getspnam(user);
  if (sp == nullptr) {
    /* No shadow entry: deny (passwd says 'x'). */
    return false;
  }
  const char* hash = sp->sp_pwdp != nullptr ? sp->sp_pwdp : "";
  if (hash[0] == '\0') {
    return true; /* no password */
  }
  if (hash[0] == '*' || hash[0] == '!') {
    return false; /* locked */
  }
  if (pass == nullptr) {
    pass = "";
  }
  char* got = crypt(pass, hash);
  return got != nullptr && std::strcmp(got, hash) == 0;
}

bool start_session(struct passwd* pw) {
  if (pw == nullptr || pw->pw_name == nullptr) {
    return false;
  }
  const char* home = pw->pw_dir != nullptr && pw->pw_dir[0] != '\0' ? pw->pw_dir
                                                                   : "/";
  const char* shell =
      pw->pw_shell != nullptr && pw->pw_shell[0] != '\0' ? pw->pw_shell
                                                        : "/bin/sh";

  if (setgid(pw->pw_gid) != 0) {
    std::perror("login: setgid");
    return false;
  }
  if (setuid(pw->pw_uid) != 0) {
    std::perror("login: setuid");
    return false;
  }
  if (chdir(home) != 0) {
    (void)chdir("/");
  }

  static char home_env[128];
  static char user_env[96];
  static char logname_env[96];
  static char shell_env[96];
  static char term_env[64];
  /* Root gets /sbin; Debian packages install into /usr/bin and /usr/sbin. */
  const char* path = pw->pw_uid == 0 ? "PATH=/sbin:/bin:/usr/bin:/usr/sbin"
                                     : "PATH=/bin:/usr/bin";
  const char* term = getenv("TERM");
  if (term == nullptr || term[0] == '\0') {
    term = boot_term();
  }
  if (term == nullptr || term[0] == '\0') {
    term = "vt100";
  }
  std::snprintf(home_env, sizeof(home_env), "HOME=%s", home);
  std::snprintf(user_env, sizeof(user_env), "USER=%s", pw->pw_name);
  std::snprintf(logname_env, sizeof(logname_env), "LOGNAME=%s", pw->pw_name);
  std::snprintf(shell_env, sizeof(shell_env), "SHELL=%s", shell);
  std::snprintf(term_env, sizeof(term_env), "TERM=%s", term);
  char* envp[] = {home_env, user_env, logname_env, shell_env, term_env,
                  const_cast<char*>(path), nullptr};
  /* A login shell is exec'd with argv[0] starting with '-' (POSIX). The
   * shell uses that to source /etc/profile and ~/.profile. */
  const char* base = shell;
  for (const char* p = shell; *p != '\0'; p++) {
    if (*p == '/') {
      base = p + 1;
    }
  }
  static char login_arg0[64];
  std::snprintf(login_arg0, sizeof(login_arg0), "-%s", base);
  char* argv[] = {login_arg0, nullptr};
  execve(shell, argv, envp);
  std::perror("login: exec");
  return false;
}

}  // namespace

int main(int argc, char** argv) {
  bool force = false;
  const char* user_arg = nullptr;
  for (int i = 1; i < argc; i++) {
    if (argv[i] == nullptr) {
      continue;
    }
    if (std::strcmp(argv[i], "-f") == 0) {
      force = true;
    } else if (argv[i][0] != '-') {
      user_arg = argv[i];
    }
  }

  /* The console delivers one byte at a time and does not echo. A pty starts
   * cooked, so login takes over the read mode and puts the saved mode back
   * before the shell starts. ssh then sees the cooked terminal. */
  termios saved{};
  const bool have_tio = tcgetattr(STDIN_FILENO, &saved) == 0;
  if (have_tio) {
    termios raw = saved;
    raw.c_lflag &= static_cast<tcflag_t>(~(ECHO | ECHONL | ICANON));
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    (void)tcsetattr(STDIN_FILENO, TCSANOW, &raw);
  }

  char user[64];
  bool ok = true;
  if (user_arg != nullptr) {
    std::snprintf(user, sizeof(user), "%s", user_arg);
  } else {
    for (;;) {
      if (!read_line("login: ", user, sizeof(user), true)) {
        ok = false;
        break;
      }
      if (user[0] != '\0') {
        break;
      }
    }
  }

  struct passwd* pw = nullptr;
  if (ok) {
    pw = getpwnam(user);
    if (pw == nullptr) {
      std::puts("Login incorrect");
      ok = false;
    }
  }

  if (ok && !force) {
    struct spwd* sp = getspnam(user);
    const char* hash = sp != nullptr && sp->sp_pwdp != nullptr ? sp->sp_pwdp : "";
    if (hash[0] != '\0') {
      char pass[128];
      if (!read_line("Password: ", pass, sizeof(pass), false)) {
        ok = false;
      } else if (!password_ok(user, pass)) {
        std::puts("Login incorrect");
        ok = false;
      }
    }
  }

  if (have_tio) {
    (void)tcsetattr(STDIN_FILENO, TCSANOW, &saved);
  }
  if (!ok) {
    return 1;
  }

  if (!start_session(pw)) {
    return 1;
  }
  return 1;
}
