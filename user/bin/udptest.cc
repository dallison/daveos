/*
 * /bin/udptest — loopback UDP smoke: bind, sendto self, recvfrom.
 *
 * Usage: udptest [port]
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <print>

int main(int argc, char** argv) {
  uint16_t port = 9999;
  if (argc >= 2) {
    unsigned long p = 0;
    for (const char* s = argv[1]; *s; s++) {
      if (*s < '0' || *s > '9') {
        std::fprintf(stderr, "udptest: bad port\n");
        return 1;
      }
      p = p * 10ul + static_cast<unsigned long>(*s - '0');
      if (p > 65535) {
        std::fprintf(stderr, "udptest: bad port\n");
        return 1;
      }
    }
    port = static_cast<uint16_t>(p);
  }

  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) {
    std::fprintf(stderr, "udptest: socket failed\n");
    return 1;
  }

  sockaddr_in local{};
  local.sin_family = AF_INET;
  local.sin_port = htons(port);
  local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

  if (bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
    std::fprintf(stderr, "udptest: bind failed\n");
    close(fd);
    return 1;
  }

  char const* msg = "hello-udp";
  sockaddr_in dest = local;
  ssize_t sent = sendto(fd, msg, std::strlen(msg), 0,
                        reinterpret_cast<sockaddr*>(&dest), sizeof(dest));
  if (sent < 0) {
    std::fprintf(stderr, "udptest: sendto failed\n");
    close(fd);
    return 1;
  }

  char buf[64]{};
  sockaddr_in src{};
  socklen_t srclen = sizeof(src);
  ssize_t got = recvfrom(fd, buf, sizeof(buf) - 1, 0,
                         reinterpret_cast<sockaddr*>(&src), &srclen);
  if (got < 0) {
    std::fprintf(stderr, "udptest: recvfrom failed\n");
    close(fd);
    return 1;
  }
  buf[got] = '\0';

  char addr_text[INET_ADDRSTRLEN]{};
  uint32_t host = ntohl(src.sin_addr.s_addr);
  if (inet_atop(host, addr_text, sizeof(addr_text)) == nullptr) {
    std::snprintf(addr_text, sizeof(addr_text), "?");
  }
  std::println("udptest: got \"{}\" from {}:{} (sent {})", buf, addr_text,
               ntohs(src.sin_port), sent);
  close(fd);
  return std::strcmp(buf, msg) == 0 ? 0 : 1;
}
