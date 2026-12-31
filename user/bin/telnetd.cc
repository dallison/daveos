/*
 * /sbin/telnetd — TCP shell listener for DaveOS (works with nc).
 *
 * Each connection gets a pseudo terminal: /bin/sh runs on the slave and the
 * socket is relayed to the pty master.
 *
 * Usage: telnetd [port]
 * Default port: 23. Daemonizes (fork + parent exits) so rcS can continue.
 *
 * QEMU user-net: hostfwd tcp::2323-:23, then on the Mac:
 *   nc localhost 2323
 */
#include "adastra_notify.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <errno.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

constexpr uint16_t kDefaultPort = 23;

/* Write all of |n| bytes; false if the peer went away. */
bool write_all(int fd, char const* buf, size_t n) {
  while (n > 0) {
    ssize_t w = write(fd, buf, n);
    if (w < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    buf += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

/* Move bytes both ways between the client socket and the pty master until
 * either side ends. The shell's end of the pty closes when the shell exits,
 * which makes the master read return end-of-file. */
void relay(int cfd, int master) {
  char buf[1024];
  for (;;) {
    pollfd fds[2] = {{cfd, POLLIN, 0}, {master, POLLIN, 0}};
    if (poll(fds, 2, -1) < 0) {
      if (errno == EINTR) {
        continue;
      }
      return;
    }
    if (fds[0].revents != 0) {
      ssize_t n = read(cfd, buf, sizeof(buf));
      if (n <= 0 || !write_all(master, buf, static_cast<size_t>(n))) {
        return;
      }
    }
    if (fds[1].revents != 0) {
      ssize_t n = read(master, buf, sizeof(buf));
      if (n <= 0 || !write_all(cfd, buf, static_cast<size_t>(n))) {
        return;
      }
    }
  }
}

/* One client session: a pty pair, with /bin/sh on the slave. The shell runs
 * in raw mode, as it did on the raw socket: no line discipline, no echo, no
 * signal characters, since sh edits and echoes its own input. */
[[noreturn]] void serve_client(int cfd) {
  static char const banner[] = "DaveOS telnetd — type help\n";
  (void)write(cfd, banner, sizeof(banner) - 1);

  int master = posix_openpt(O_RDWR | O_NOCTTY);
  char slave_name[32];
  if (master < 0 || grantpt(master) < 0 || unlockpt(master) < 0 ||
      ptsname_r(master, slave_name, sizeof(slave_name)) != 0) {
    static char const fail[] = "telnetd: pty setup failed\n";
    (void)write(cfd, fail, sizeof(fail) - 1);
    _exit(1);
  }

  pid_t shell = fork();
  if (shell < 0) {
    _exit(1);
  }
  if (shell == 0) {
    close(master);
    close(cfd);
    if (setsid() < 0) {
      _exit(1);
    }
    int slave = open(slave_name, O_RDWR | O_NOCTTY);
    if (slave < 0) {
      _exit(1);
    }
    (void)ioctl(slave, TIOCSCTTY, 0);
    termios t{};
    if (tcgetattr(slave, &t) == 0) {
      cfmakeraw(&t);
      (void)tcsetattr(slave, TCSANOW, &t);
    }
    if (dup2(slave, STDIN_FILENO) < 0 || dup2(slave, STDOUT_FILENO) < 0 ||
        dup2(slave, STDERR_FILENO) < 0) {
      _exit(1);
    }
    if (slave > STDERR_FILENO) {
      close(slave);
    }

    char* argv[] = {const_cast<char*>("/bin/sh"), nullptr};
    execv(argv[0], argv);
    static char const fail[] = "telnetd: exec /bin/sh failed\n";
    (void)write(STDERR_FILENO, fail, sizeof(fail) - 1);
    _exit(127);
  }

  relay(cfd, master);
  close(master);
  int status = 0;
  (void)waitpid(shell, &status, 0);
  _exit(0);
}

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

}  // namespace

int main(int argc, char** argv) {
  uint16_t port = kDefaultPort;
  bool foreground = false;
  int argi = 1;
  if (argi < argc && std::strcmp(argv[argi], "-f") == 0) {
    foreground = true;
    argi++;
  }
  if (argi < argc) {
    port = parse_port(argv[argi]);
    if (port == 0) {
      std::fprintf(stderr, "telnetd: bad port\n");
      return 1;
    }
  }

  if (!foreground) {
    /* Daemonize so /etc/init.d/rcS can continue to getty. */
    pid_t daemon = fork();
    if (daemon < 0) {
      std::fprintf(stderr, "telnetd: fork failed\n");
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
  addr.sin_port = htons(port);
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
  char port_text[16];
  std::snprintf(port_text, sizeof(port_text), "%u", static_cast<unsigned>(port));
  static char const listening[] = "telnetd: listening on 0.0.0.0:";
  (void)write(STDERR_FILENO, listening, sizeof(listening) - 1);
  (void)write(STDERR_FILENO, port_text, std::strlen(port_text));
  (void)write(STDERR_FILENO, "\n", 1);

  for (;;) {
    sockaddr_in peer{};
    socklen_t peerlen = sizeof(peer);
    int cfd = accept(lfd, reinterpret_cast<sockaddr*>(&peer), &peerlen);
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
      std::fprintf(stderr, "telnetd: accept: %s\n", std::strerror(errno));
      return 1;
    }

    pid_t child = fork();
    if (child < 0) {
      close(cfd);
      continue;
    }
    if (child == 0) {
      close(lfd);
      serve_client(cfd);
    }
    close(cfd);
    /* One session at a time (waitpid has no WNOHANG yet). */
    int status = 0;
    (void)waitpid(child, &status, 0);
  }
}
