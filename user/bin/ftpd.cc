/*
 * /sbin/ftpd — Minimal RFC 959 FTP server for DaveOS.
 *
 * Usage: ftpd [-f] [ctrl_port [data_port]]
 * Defaults: ctrl_port=21, data_port=2122.
 *
 * Uses a single fixed passive data port so QEMU user-mode networking only
 * needs two forwards:
 *   -netdev user,id=net0,hostfwd=tcp::2121-:21,hostfwd=tcp::2122-:2122
 *
 * On macOS, use tools/daveftp.py (or Python ftplib) against 127.0.0.1:2121.
 */
#include "adastra_notify.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

constexpr uint16_t kDefaultCtrlPort = 21;
constexpr uint16_t kDefaultDataPort = 2122;

uint16_t parse_port(char const* s) {
  if (s == nullptr || *s == '\0') {
    return 0;
  }
  unsigned long p = 0;
  for (char const* c = s; *c; c++) {
    if (*c < '0' || *c > '9') {
      return 0;
    }
    p = p * 10ul + static_cast<unsigned long>(*c - '0');
    if (p > 65535) {
      return 0;
    }
  }
  return static_cast<uint16_t>(p);
}

bool write_all(int fd, char const* buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = write(fd, buf + off, len - off);
    if (n <= 0) {
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

void send_reply(int fd, int code, char const* msg) {
  char line[512];
  int n = std::snprintf(line, sizeof(line), "%d %s\r\n", code, msg);
  if (n > 0) {
    (void)write_all(fd, line, static_cast<size_t>(n));
  }
}

bool read_line(int fd, char* buf, size_t cap) {
  size_t n = 0;
  while (n + 1 < cap) {
    char c = 0;
    ssize_t r = read(fd, &c, 1);
    if (r <= 0) {
      return n > 0;
    }
    if (c == '\r') {
      continue;
    }
    if (c == '\n') {
      buf[n] = '\0';
      return true;
    }
    buf[n++] = c;
  }
  buf[n] = '\0';
  return true;
}

bool cmd_eq(char const* a, char const* b) {
  while (*a && *b) {
    if (std::toupper(static_cast<unsigned char>(*a)) !=
        std::toupper(static_cast<unsigned char>(*b))) {
      return false;
    }
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

int open_pasv_listener(uint16_t data_port) {
  int lfd = socket(AF_INET, SOCK_STREAM, 0);
  if (lfd < 0) {
    return -1;
  }
  int yes = 1;
  (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(data_port);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    close(lfd);
    return -1;
  }
  if (listen(lfd, 2) != 0) {
    close(lfd);
    return -1;
  }
  return lfd;
}

int accept_data(int& pasv_fd) {
  if (pasv_fd < 0) {
    return -1;
  }
  sockaddr_in peer{};
  socklen_t peer_len = sizeof(peer);
  int dfd = accept(pasv_fd, reinterpret_cast<sockaddr*>(&peer), &peer_len);
  close(pasv_fd);
  pasv_fd = -1;
  return dfd;
}

void handle_list(int cfd, int& pasv_fd, char const* arg) {
  char const* dir_path = (arg != nullptr && *arg != '\0') ? arg : ".";
  DIR* d = opendir(dir_path);
  if (d == nullptr) {
    send_reply(cfd, 550, "Cannot open directory");
    return;
  }
  send_reply(cfd, 150, "Opening data connection for LIST");
  int dfd = accept_data(pasv_fd);
  if (dfd < 0) {
    closedir(d);
    send_reply(cfd, 425, "Cannot open data connection");
    return;
  }

  while (dirent* ent = readdir(d)) {
    if (std::strcmp(ent->d_name, ".") == 0 ||
        std::strcmp(ent->d_name, "..") == 0) {
      continue;
    }
    char full[512];
    if (std::strcmp(dir_path, ".") == 0) {
      std::snprintf(full, sizeof(full), "%s", ent->d_name);
    } else {
      std::snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
    }
    struct stat st{};
    char line[600];
    if (stat(full, &st) == 0) {
      char kind = S_ISDIR(st.st_mode) ? 'd' : '-';
      int n = std::snprintf(
          line, sizeof(line), "%crwxr-xr-x 1 root root %10lu %s\r\n", kind,
          static_cast<unsigned long>(st.st_size), ent->d_name);
      if (n > 0) {
        (void)write_all(dfd, line, static_cast<size_t>(n));
      }
    } else {
      int n = std::snprintf(line, sizeof(line), "%s\r\n", ent->d_name);
      if (n > 0) {
        (void)write_all(dfd, line, static_cast<size_t>(n));
      }
    }
  }
  closedir(d);
  close(dfd);
  send_reply(cfd, 226, "Transfer complete");
}

void handle_retr(int cfd, int& pasv_fd, char const* path) {
  if (path == nullptr || *path == '\0') {
    send_reply(cfd, 501, "Missing filename");
    return;
  }
  int ffd = open(path, O_RDONLY, 0);
  if (ffd < 0) {
    send_reply(cfd, 550, "Cannot open file");
    return;
  }
  send_reply(cfd, 150, "Opening data connection for RETR");
  int dfd = accept_data(pasv_fd);
  if (dfd < 0) {
    close(ffd);
    send_reply(cfd, 425, "Cannot open data connection");
    return;
  }

  char buf[4096];
  bool ok = true;
  for (;;) {
    ssize_t r = read(ffd, buf, sizeof(buf));
    if (r < 0) {
      ok = false;
      break;
    }
    if (r == 0) {
      break;
    }
    if (!write_all(dfd, buf, static_cast<size_t>(r))) {
      ok = false;
      break;
    }
  }
  close(ffd);
  close(dfd);
  if (ok) {
    send_reply(cfd, 226, "Transfer complete");
  } else {
    send_reply(cfd, 426, "Transfer aborted");
  }
}

void handle_stor(int cfd, int& pasv_fd, char const* path) {
  if (path == nullptr || *path == '\0') {
    send_reply(cfd, 501, "Missing filename");
    return;
  }
  int ffd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (ffd < 0) {
    send_reply(cfd, 550, "Cannot create file");
    return;
  }
  send_reply(cfd, 150, "Opening data connection for STOR");
  int dfd = accept_data(pasv_fd);
  if (dfd < 0) {
    close(ffd);
    send_reply(cfd, 425, "Cannot open data connection");
    return;
  }

  char buf[4096];
  bool ok = true;
  for (;;) {
    ssize_t r = read(dfd, buf, sizeof(buf));
    if (r < 0) {
      ok = false;
      break;
    }
    if (r == 0) {
      break;
    }
    if (!write_all(ffd, buf, static_cast<size_t>(r))) {
      ok = false;
      break;
    }
  }
  close(ffd);
  close(dfd);
  if (ok) {
    send_reply(cfd, 226, "Transfer complete");
  } else {
    send_reply(cfd, 451, "Write failed");
  }
}

void handle_site(int cfd, char const* arg) {
  if (arg == nullptr) {
    send_reply(cfd, 501, "Missing SITE command");
    return;
  }
  /* SITE CHMOD <octal> <path> */
  char sub[32];
  char mode_str[32];
  char path[256];
  if (std::sscanf(arg, "%31s %31s %255s", sub, mode_str, path) == 3 &&
      cmd_eq(sub, "CHMOD")) {
    unsigned long mode = 0;
    for (char const* c = mode_str; *c; c++) {
      if (*c < '0' || *c > '7') {
        send_reply(cfd, 501, "Bad mode");
        return;
      }
      mode = (mode << 3) | static_cast<unsigned long>(*c - '0');
    }
    if (chmod(path, static_cast<mode_t>(mode)) == 0) {
      send_reply(cfd, 200, "CHMOD ok");
    } else {
      send_reply(cfd, 550, "CHMOD failed");
    }
    return;
  }
  send_reply(cfd, 502, "SITE command not implemented");
}

[[noreturn]] void serve_client(int cfd, uint16_t data_port) {
  (void)chdir("/");
  send_reply(cfd, 220, "DaveOS ftpd ready");

  int pasv_fd = -1;
  char line[512];
  while (read_line(cfd, line, sizeof(line))) {
    char* sp = std::strchr(line, ' ');
    char const* arg = "";
    if (sp != nullptr) {
      *sp = '\0';
      arg = sp + 1;
      while (*arg == ' ') {
        arg++;
      }
    }

    if (cmd_eq(line, "USER")) {
      send_reply(cfd, 331, "User ok, send password");
    } else if (cmd_eq(line, "PASS")) {
      send_reply(cfd, 230, "Logged in");
    } else if (cmd_eq(line, "SYST")) {
      send_reply(cfd, 215, "UNIX Type: L8");
    } else if (cmd_eq(line, "FEAT")) {
      static char const feat[] = "211-Features:\r\n SIZE\r\n211 End\r\n";
      (void)write_all(cfd, feat, sizeof(feat) - 1);
    } else if (cmd_eq(line, "TYPE")) {
      send_reply(cfd, 200, "Type set");
    } else if (cmd_eq(line, "NOOP")) {
      send_reply(cfd, 200, "OK");
    } else if (cmd_eq(line, "PWD") || cmd_eq(line, "XPWD")) {
      char cwd[256];
      if (getcwd(cwd, sizeof(cwd)) != nullptr) {
        char msg[300];
        std::snprintf(msg, sizeof(msg), "\"%s\" is current directory", cwd);
        send_reply(cfd, 257, msg);
      } else {
        send_reply(cfd, 550, "getcwd failed");
      }
    } else if (cmd_eq(line, "CWD")) {
      if (*arg != '\0' && chdir(arg) == 0) {
        send_reply(cfd, 250, "Directory changed");
      } else {
        send_reply(cfd, 550, "Failed to change directory");
      }
    } else if (cmd_eq(line, "CDUP")) {
      if (chdir("..") == 0) {
        send_reply(cfd, 250, "Directory changed");
      } else {
        send_reply(cfd, 550, "Failed to change directory");
      }
    } else if (cmd_eq(line, "MKD") || cmd_eq(line, "XMKD")) {
      if (*arg != '\0' && mkdir(arg, 0755) == 0) {
        char msg[300];
        std::snprintf(msg, sizeof(msg), "\"%s\" created", arg);
        send_reply(cfd, 257, msg);
      } else {
        send_reply(cfd, 550, "mkdir failed");
      }
    } else if (cmd_eq(line, "RMD") || cmd_eq(line, "XRMD")) {
      if (*arg != '\0' && rmdir(arg) == 0) {
        send_reply(cfd, 250, "Directory removed");
      } else {
        send_reply(cfd, 550, "rmdir failed");
      }
    } else if (cmd_eq(line, "DELE")) {
      if (*arg != '\0' && unlink(arg) == 0) {
        send_reply(cfd, 250, "Deleted");
      } else {
        send_reply(cfd, 550, "Delete failed");
      }
    } else if (cmd_eq(line, "SIZE")) {
      struct stat st{};
      if (*arg != '\0' && stat(arg, &st) == 0) {
        char msg[32];
        std::snprintf(msg, sizeof(msg), "%lu",
                      static_cast<unsigned long>(st.st_size));
        send_reply(cfd, 213, msg);
      } else {
        send_reply(cfd, 550, "No such file");
      }
    } else if (cmd_eq(line, "PASV")) {
      if (pasv_fd >= 0) {
        close(pasv_fd);
        pasv_fd = -1;
      }
      pasv_fd = open_pasv_listener(data_port);
      if (pasv_fd < 0) {
        send_reply(cfd, 425, "Cannot open passive listener");
      } else {
        char msg[96];
        std::snprintf(msg, sizeof(msg),
                      "Entering Passive Mode (127,0,0,1,%u,%u).",
                      static_cast<unsigned>(data_port >> 8),
                      static_cast<unsigned>(data_port & 0xffu));
        send_reply(cfd, 227, msg);
      }
    } else if (cmd_eq(line, "LIST")) {
      handle_list(cfd, pasv_fd, arg);
    } else if (cmd_eq(line, "RETR")) {
      handle_retr(cfd, pasv_fd, arg);
    } else if (cmd_eq(line, "STOR")) {
      handle_stor(cfd, pasv_fd, arg);
    } else if (cmd_eq(line, "SITE")) {
      handle_site(cfd, arg);
    } else if (cmd_eq(line, "QUIT")) {
      send_reply(cfd, 221, "Goodbye");
      break;
    } else {
      send_reply(cfd, 502, "Command not implemented");
    }
  }

  if (pasv_fd >= 0) {
    close(pasv_fd);
  }
  close(cfd);
  _exit(0);
}

}  // namespace

int main(int argc, char** argv) {
  uint16_t ctrl_port = kDefaultCtrlPort;
  uint16_t data_port = kDefaultDataPort;
  bool foreground = false;
  int argi = 1;
  if (argi < argc && std::strcmp(argv[argi], "-f") == 0) {
    foreground = true;
    argi++;
  }
  if (argi < argc) {
    ctrl_port = parse_port(argv[argi++]);
    if (ctrl_port == 0) {
      std::fprintf(stderr, "ftpd: bad ctrl port\n");
      return 1;
    }
  }
  if (argi < argc) {
    data_port = parse_port(argv[argi++]);
    if (data_port == 0) {
      std::fprintf(stderr, "ftpd: bad data port\n");
      return 1;
    }
  }

  if (!foreground) {
    pid_t daemon = fork();
    if (daemon < 0) {
      std::fprintf(stderr, "ftpd: fork failed\n");
      return 1;
    }
    if (daemon > 0) {
      return 0;
    }
    (void)setsid();
  }

  int lfd = socket(AF_INET, SOCK_STREAM, 0);
  if (lfd < 0) {
    return 1;
  }
  int yes = 1;
  (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(ctrl_port);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    close(lfd);
    return 1;
  }
  if (listen(lfd, 4) != 0) {
    close(lfd);
    return 1;
  }

  adastra_notify_ready();
  char msg[96];
  int n = std::snprintf(msg, sizeof(msg),
                        "ftpd: listening on 0.0.0.0:%u (pasv %u)\n",
                        static_cast<unsigned>(ctrl_port),
                        static_cast<unsigned>(data_port));
  if (n > 0) {
    (void)write_all(STDERR_FILENO, msg, static_cast<size_t>(n));
  }

  for (;;) {
    /* Reap any finished client workers without blocking. */
    while (waitpid(-1, nullptr, WNOHANG) > 0) {
    }
    sockaddr_in peer{};
    socklen_t peer_len = sizeof(peer);
    int cfd = accept(lfd, reinterpret_cast<sockaddr*>(&peer), &peer_len);
    if (cfd < 0) {
      if (errno == EINTR || errno == ECONNABORTED || errno == EAGAIN) {
        continue;
      }
      if (errno == EMFILE || errno == ENFILE || errno == ENOMEM ||
          errno == ENOBUFS) {
        sleep(1);
        continue;
      }
      /* The listener is dead, e.g. because netd restarted, and would fail
       * at once every time. Exit so AdAstra starts a new one. */
      std::fprintf(stderr, "ftpd: accept: %s\n", std::strerror(errno));
      return 1;
    }
    pid_t pid = fork();
    if (pid == 0) {
      close(lfd);
      serve_client(cfd, data_port);
    }
    close(cfd);
  }
}
