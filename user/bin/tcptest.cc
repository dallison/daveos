/*
 * /bin/tcptest — loopback TCP smoke: listen, connect, accept, write/read.
 *
 * Usage: tcptest [port]
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <print>

int main(int argc, char** argv) {
  uint16_t port = 7777;
  if (argc >= 2) {
    unsigned long p = 0;
    for (const char* s = argv[1]; *s; s++) {
      if (*s < '0' || *s > '9') {
        std::fprintf(stderr, "tcptest: bad port\n");
        return 1;
      }
      p = p * 10ul + static_cast<unsigned long>(*s - '0');
      if (p > 65535) {
        std::fprintf(stderr, "tcptest: bad port\n");
        return 1;
      }
    }
    port = static_cast<uint16_t>(p);
  }

  int lfd = socket(AF_INET, SOCK_STREAM, 0);
  if (lfd < 0) {
    std::fprintf(stderr, "tcptest: listen socket failed\n");
    return 1;
  }

  sockaddr_in local{};
  local.sin_family = AF_INET;
  local.sin_port = htons(port);
  local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(lfd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
    std::fprintf(stderr, "tcptest: bind failed\n");
    close(lfd);
    return 1;
  }
  if (listen(lfd, 1) != 0) {
    std::fprintf(stderr, "tcptest: listen failed\n");
    close(lfd);
    return 1;
  }

  int cfd = socket(AF_INET, SOCK_STREAM, 0);
  if (cfd < 0) {
    std::fprintf(stderr, "tcptest: client socket failed\n");
    close(lfd);
    return 1;
  }
  sockaddr_in dest = local;
  if (connect(cfd, reinterpret_cast<sockaddr*>(&dest), sizeof(dest)) != 0) {
    std::fprintf(stderr, "tcptest: connect failed\n");
    close(cfd);
    close(lfd);
    return 1;
  }

  sockaddr_in peer{};
  socklen_t peerlen = sizeof(peer);
  int afd = accept(lfd, reinterpret_cast<sockaddr*>(&peer), &peerlen);
  if (afd < 0) {
    std::fprintf(stderr, "tcptest: accept failed\n");
    close(cfd);
    close(lfd);
    return 1;
  }

  char const* msg = "hello-tcp";
  if (write(cfd, msg, std::strlen(msg)) < 0) {
    std::fprintf(stderr, "tcptest: client write failed\n");
    return 1;
  }

  char buf[64]{};
  ssize_t n = read(afd, buf, sizeof(buf) - 1);
  if (n < 0) {
    std::fprintf(stderr, "tcptest: server read failed\n");
    return 1;
  }
  buf[n] = '\0';

  char const* reply = "ack-tcp";
  if (write(afd, reply, std::strlen(reply)) < 0) {
    std::fprintf(stderr, "tcptest: server write failed\n");
    return 1;
  }
  char rbuf[64]{};
  ssize_t rn = read(cfd, rbuf, sizeof(rbuf) - 1);
  if (rn < 0) {
    std::fprintf(stderr, "tcptest: client read failed\n");
    return 1;
  }
  rbuf[rn] = '\0';

  char addr_text[INET_ADDRSTRLEN]{};
  uint32_t host = ntohl(peer.sin_addr.s_addr);
  if (inet_atop(host, addr_text, sizeof(addr_text)) == nullptr) {
    std::snprintf(addr_text, sizeof(addr_text), "?");
  }
  std::println("tcptest: got \"{}\" from {}:{}, reply \"{}\"", buf, addr_text,
               ntohs(peer.sin_port), rbuf);

  close(afd);
  close(cfd);
  close(lfd);
  return (std::strcmp(buf, msg) == 0 && std::strcmp(rbuf, reply) == 0) ? 0 : 1;
}
