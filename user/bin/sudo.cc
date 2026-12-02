/*
 * /bin/sudo — run a command as root.
 *
 * Usage: sudo [-u user] command [args...]
 *
 * Must be setuid-root. Authorization comes from /etc/sudoers:
 *   user ALL=(ALL) [NOPASSWD:] ALL
 */
#include <crypt.h>
#include <pwd.h>
#include <stdlib.h>
#include <shadow.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>

namespace {

constexpr const char* kSudoers = "/etc/sudoers";

/* ConsoleDevice has no line-discipline echo; password stay silent. */
bool read_line(const char* prompt, char* buf, size_t cap) {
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
  }
}

bool password_ok(const char* user, const char* pass) {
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
  char* got = crypt(pass != nullptr ? pass : "", hash);
  return got != nullptr && std::strcmp(got, hash) == 0;
}

enum class Auth { Deny, NeedPass, NoPass };

Auth check_sudoers(const char* user) {
  int fd = open(kSudoers, O_RDONLY);
  if (fd < 0) {
    return Auth::Deny;
  }
  Auth result = Auth::Deny;
  char line[256];
  size_t n = 0;
  for (;;) {
    char c = 0;
    ssize_t r = read(fd, &c, 1);
    if (r < 0) {
      close(fd);
      return Auth::Deny;
    }
    if (r == 0 || c == '\n') {
      line[n] = '\0';
      n = 0;
      if (line[0] != '\0' && line[0] != '#') {
        char* p = line;
        while (*p == ' ' || *p == '\t') {
          p++;
        }
        char* name = p;
        while (*p != '\0' && *p != ' ' && *p != '\t') {
          p++;
        }
        if (*p != '\0') {
          *p++ = '\0';
        }
        if (std::strcmp(name, user) == 0 || std::strcmp(name, "ALL") == 0) {
          result = Auth::NeedPass;
          if (std::strstr(p, "NOPASSWD") != nullptr) {
            result = Auth::NoPass;
          }
          /* Keep scanning so a later NOPASSWD line can win. */
          if (result == Auth::NoPass) {
            close(fd);
            return result;
          }
        }
      }
      if (r == 0) {
        break;
      }
      continue;
    }
    if (n + 1 < sizeof(line)) {
      line[n++] = c;
    }
  }
  close(fd);
  return result;
}

}  // namespace

int main(int argc, char** argv) {
  int argi = 1;
  const char* run_as = "root";
  if (argi < argc && argv[argi] != nullptr &&
      std::strcmp(argv[argi], "-u") == 0) {
    argi++;
    if (argi >= argc || argv[argi] == nullptr) {
      std::fputs("usage: sudo [-u user] command [args...]\n", stderr);
      return 1;
    }
    run_as = argv[argi++];
  }
  if (argi >= argc || argv[argi] == nullptr) {
    std::fputs("usage: sudo [-u user] command [args...]\n", stderr);
    return 1;
  }

  uid_t ruid = getuid();
  struct passwd* caller = getpwuid(ruid);
  if (caller == nullptr || caller->pw_name == nullptr) {
    std::fputs("sudo: unknown caller\n", stderr);
    return 1;
  }

  if (ruid != 0) {
    Auth auth = check_sudoers(caller->pw_name);
    if (auth == Auth::Deny) {
      std::fprintf(stderr, "sudo: %s is not in the sudoers file\n",
                   caller->pw_name);
      return 1;
    }
    if (auth == Auth::NeedPass) {
      char pass[128];
      char prompt[96];
      std::snprintf(prompt, sizeof(prompt), "[sudo] password for %s: ",
                    caller->pw_name);
      if (!read_line(prompt, pass, sizeof(pass)) ||
          !password_ok(caller->pw_name, pass)) {
        std::fputs("sudo: sorry, try again\n", stderr);
        return 1;
      }
    }
  }

  struct passwd* target = getpwnam(run_as);
  if (target == nullptr) {
    std::fprintf(stderr, "sudo: unknown user %s\n", run_as);
    return 1;
  }

  if (setgid(target->pw_gid) != 0 || setuid(target->pw_uid) != 0) {
    std::perror("sudo: setuid");
    return 1;
  }

  /* Like sudo's secure_path: the command sees the system path, so admin
   * tools in /sbin resolve even when the caller's PATH is just /bin. */
  (void)setenv("PATH", "/sbin:/bin", 1);
  execvp(argv[argi], argv + argi);
  std::perror("sudo");
  return 127;
}
