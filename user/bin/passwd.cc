/*
 * /bin/passwd — change a user's password in /etc/shadow.
 *
 * Usage: passwd [username]
 *
 * Must be setuid-root. Non-root may only change their own password.
 */
#include <crypt.h>
#include <fcntl.h>
#include <pwd.h>
#include <shadow.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr const char* kShadowPath = "/etc/shadow";
constexpr size_t kLineMax = 256;

/* ConsoleDevice has no line-discipline echo; passwords stay silent. */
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
    return pass == nullptr || pass[0] == '\0';
  }
  if (hash[0] == '*' || hash[0] == '!') {
    return false;
  }
  char* got = crypt(pass != nullptr ? pass : "", hash);
  return got != nullptr && std::strcmp(got, hash) == 0;
}

bool load_shadow(std::vector<std::string>* lines) {
  int fd = open(kShadowPath, O_RDONLY);
  if (fd < 0) {
    std::perror("passwd: open /etc/shadow");
    return false;
  }
  std::string cur;
  char buf[256];
  for (;;) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0) {
      close(fd);
      return false;
    }
    if (n == 0) {
      break;
    }
    for (ssize_t i = 0; i < n; i++) {
      if (buf[i] == '\n') {
        lines->push_back(cur);
        cur.clear();
      } else {
        cur.push_back(buf[i]);
      }
    }
  }
  if (!cur.empty()) {
    lines->push_back(cur);
  }
  close(fd);
  return true;
}

bool write_shadow(const std::vector<std::string>& lines) {
  int fd = open(kShadowPath, O_WRONLY | O_TRUNC);
  if (fd < 0) {
    std::perror("passwd: rewrite /etc/shadow");
    return false;
  }
  for (const std::string& line : lines) {
    if (write(fd, line.data(), line.size()) !=
            static_cast<ssize_t>(line.size()) ||
        write(fd, "\n", 1) != 1) {
      close(fd);
      return false;
    }
  }
  close(fd);
  return true;
}

bool replace_hash(std::vector<std::string>* lines, const char* user,
                  const char* new_hash) {
  for (std::string& line : *lines) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    size_t colon = line.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    if (line.compare(0, colon, user) != 0) {
      continue;
    }
    size_t second = line.find(':', colon + 1);
    if (second == std::string::npos) {
      line = std::string(user) + ":" + new_hash + ":::::::";
    } else {
      line = std::string(user) + ":" + new_hash + line.substr(second);
    }
    return true;
  }
  return false;
}

}  // namespace

int main(int argc, char** argv) {
  uid_t ruid = getuid();
  struct passwd* self = getpwuid(ruid);
  if (self == nullptr || self->pw_name == nullptr) {
    std::fputs("passwd: unknown user\n", stderr);
    return 1;
  }

  const char* target = self->pw_name;
  if (argc >= 2 && argv[1] != nullptr && argv[1][0] != '\0') {
    if (ruid != 0 && std::strcmp(argv[1], self->pw_name) != 0) {
      std::fputs("passwd: only root may change another user's password\n",
                 stderr);
      return 1;
    }
    target = argv[1];
  }

  struct passwd* pw = getpwnam(target);
  if (pw == nullptr) {
    std::fprintf(stderr, "passwd: user '%s' does not exist\n", target);
    return 1;
  }

  if (ruid != 0) {
    char cur[128];
    if (!read_line("Current password: ", cur, sizeof(cur)) ||
        !password_ok(target, cur)) {
      std::fputs("passwd: Authentication token manipulation error\n", stderr);
      return 1;
    }
  }

  char neu[128];
  char neu2[128];
  if (!read_line("New password: ", neu, sizeof(neu))) {
    return 1;
  }
  if (!read_line("Retype new password: ", neu2, sizeof(neu2))) {
    return 1;
  }
  if (std::strcmp(neu, neu2) != 0) {
    std::fputs("passwd: passwords do not match\n", stderr);
    return 1;
  }

  char* hash = crypt(neu, "$d$");
  if (hash == nullptr) {
    std::fputs("passwd: crypt failed\n", stderr);
    return 1;
  }
  /* Empty new password ⇒ empty shadow field (no password). */
  const char* store = neu[0] == '\0' ? "" : hash;

  std::vector<std::string> lines;
  if (!load_shadow(&lines) || !replace_hash(&lines, target, store) ||
      !write_shadow(lines)) {
    std::fputs("passwd: failed to update /etc/shadow\n", stderr);
    return 1;
  }
  std::puts("passwd: password updated successfully");
  return 0;
}
