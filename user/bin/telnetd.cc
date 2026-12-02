/*
 * /sbin/telnetd — TCP shell listener for DaveOS (raw stream; works with nc).
 *
 * Usage: telnetd [port]
 * Default port: 23. Daemonizes (fork + parent exits) so rcS can continue.
 *
 * QEMU user-net: hostfwd tcp::2323-:23, then on the Mac:
 *   nc localhost 2323
 */
#include <arpa/inet.h>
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

[[noreturn]] void serve_client(int cfd) {
  static char const banner[] = "DaveOS telnetd — type help\n";
  (void)write(cfd, banner, sizeof(banner) - 1);

  if (dup2(cfd, STDIN_FILENO) < 0 || dup2(cfd, STDOUT_FILENO) < 0 ||
      dup2(cfd, STDERR_FILENO) < 0) {
    _exit(1);
  }
  if (cfd > STDERR_FILENO) {
    close(cfd);
  }

  char* argv[] = {const_cast<char*>("/bin/sh"), nullptr};
  execv(argv[0], argv);
  static char const fail[] = "telnetd: exec /bin/sh failed\n";
  (void)write(STDERR_FILENO, fail, sizeof(fail) - 1);
  _exit(127);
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
      continue;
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
