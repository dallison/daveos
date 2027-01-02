/*
 * /sbin/syslogd — local syslog receiver.
 *
 * Listens on the /dev/log datagram socket and appends each message to
 * /var/log/syslog. Clients (libc syslog) send RFC 5424. Messages that are
 * not RFC 5424, including RFC 3164, are stored as received.
 *
 *   syslogd [-n]
 *
 * -n stays in the foreground. Without it, the process daemonizes so a boot
 * script can continue.
 */
#include "adastra_notify.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

constexpr char k_sock[] = "/dev/log";
constexpr char k_file[] = "/var/log/syslog";

volatile sig_atomic_t g_stop = 0;

void on_stop(int sig) {
  (void)sig;
  g_stop = 1;
}

void usage() {
  static char const text[] = "usage: syslogd [-n]\n";
  (void)write(STDERR_FILENO, text, sizeof(text) - 1);
}

bool write_all(int fd, char const* buf, size_t n) {
  while (n > 0) {
    ssize_t w = write(fd, buf, n);
    if (w < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (w == 0) {
      return false;
    }
    buf += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

bool ensure_dir(char const* path) {
  if (mkdir(path, 0755) == 0 || errno == EEXIST) {
    return true;
  }
  return false;
}

int listen_sock() {
  struct sockaddr_un addr;
  int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
  if (fd < 0) {
    return -1;
  }
  (void)unlink(k_sock);
  std::memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, k_sock, sizeof(k_sock));
  if (bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
    close(fd);
    return -1;
  }
  (void)chmod(k_sock, 0666);
  return fd;
}

void serve(int sock, int log) {
  char buf[1024];
  while (g_stop == 0) {
    ssize_t n = recv(sock, buf, sizeof(buf), 0);
    size_t len;
    if (n < 0) {
      if (errno == EINTR) {
        if (g_stop != 0) {
          break;
        }
        continue;
      }
      break;
    }
    if (n == 0) {
      continue;
    }
    len = static_cast<size_t>(n);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) {
      len--;
    }
    if (len == 0) {
      continue;
    }
    if (!write_all(log, buf, len) || !write_all(log, "\n", 1)) {
      break;
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  int foreground = 0;
  int sock;
  int log;
  struct sigaction act;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "-n") == 0) {
      foreground = 1;
    } else if (std::strcmp(argv[i], "-h") == 0 ||
               std::strcmp(argv[i], "--help") == 0) {
      usage();
      return 0;
    } else {
      usage();
      return 1;
    }
  }

  if (foreground == 0) {
    pid_t pid = fork();
    if (pid < 0) {
      return 1;
    }
    if (pid > 0) {
      _exit(0);
    }
    (void)setsid();
  }

  std::memset(&act, 0, sizeof(act));
  act.sa_handler = on_stop;
  (void)sigaction(SIGTERM, &act, nullptr);
  (void)sigaction(SIGINT, &act, nullptr);

  if (!ensure_dir("/var") || !ensure_dir("/var/log")) {
    static char const text[] = "syslogd: cannot create /var/log\n";
    (void)write(STDERR_FILENO, text, sizeof(text) - 1);
    return 1;
  }
  sock = listen_sock();
  if (sock < 0) {
    static char const text[] = "syslogd: cannot bind /dev/log\n";
    (void)write(STDERR_FILENO, text, sizeof(text) - 1);
    return 1;
  }
  log = open(k_file, O_WRONLY | O_CREAT | O_APPEND, 0644);
  if (log < 0) {
    static char const text[] = "syslogd: cannot open /var/log/syslog\n";
    (void)write(STDERR_FILENO, text, sizeof(text) - 1);
    close(sock);
    (void)unlink(k_sock);
    return 1;
  }

  {
    static char const text[] = "syslogd: ready\n";
    (void)write(STDERR_FILENO, text, sizeof(text) - 1);
  }
  adastra_notify_ready();
  serve(sock, log);
  close(log);
  close(sock);
  (void)unlink(k_sock);
  return 0;
}
