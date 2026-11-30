/*
 * /bin/nc — TCP/UDP swiss army knife (subset).
 *
 *   nc [-l] [-u] [-p port] [host] [port]
 *
 * -l listen; -u UDP; default TCP connect/listen.
 */
#include "line_io.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {

class Netcat {
 public:
  struct Options {
    bool listen = false;
    bool udp = false;
    uint16_t local_port = 0;
    const char* host = nullptr;
    uint16_t port = 0;
  };

  static void usage() {
    std::println(stderr, "usage: nc [-lu] [-p port] [host] [port]");
  }

  static std::optional<uint16_t> parse_port(std::string_view s) {
    auto v = binutil::parse_ull(s);
    if (!v || *v == 0 || *v > 65535) {
      return std::nullopt;
    }
    return static_cast<uint16_t>(*v);
  }

  static std::optional<Options> parse(int argc, char** argv) {
    Options o;
    std::vector<const char*> pos;
    for (int i = 1; i < argc; i++) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        usage();
        std::exit(0);
      }
      if (a == "-l") {
        o.listen = true;
        continue;
      }
      if (a == "-u") {
        o.udp = true;
        continue;
      }
      if (a == "-p") {
        if (i + 1 >= argc) {
          usage();
          return std::nullopt;
        }
        auto p = parse_port(argv[++i]);
        if (!p) {
          std::println(stderr, "nc: bad port");
          return std::nullopt;
        }
        o.local_port = *p;
        continue;
      }
      if (a.starts_with("-")) {
        std::println(stderr, "nc: invalid option '{}'", a);
        return std::nullopt;
      }
      pos.push_back(argv[i]);
    }
    if (o.listen) {
      if (pos.size() == 1) {
        auto p = parse_port(pos[0]);
        if (!p) {
          std::println(stderr, "nc: bad port");
          return std::nullopt;
        }
        o.port = *p;
      } else if (pos.size() == 2) {
        o.host = pos[0];
        auto p = parse_port(pos[1]);
        if (!p) {
          return std::nullopt;
        }
        o.port = *p;
      } else if (o.local_port != 0) {
        o.port = o.local_port;
      } else {
        usage();
        return std::nullopt;
      }
    } else {
      if (pos.size() != 2) {
        usage();
        return std::nullopt;
      }
      o.host = pos[0];
      auto p = parse_port(pos[1]);
      if (!p) {
        std::println(stderr, "nc: bad port");
        return std::nullopt;
      }
      o.port = *p;
    }
    return o;
  }

  static int pump(int fd) {
    pollfd fds[2]{};
    fds[0].fd = 0;
    fds[0].events = POLLIN;
    fds[1].fd = fd;
    fds[1].events = POLLIN;
    char buf[4096];
    for (;;) {
      int rc = ::poll(fds, 2, -1);
      if (rc < 0) {
        return 1;
      }
      if (fds[0].revents & POLLIN) {
        ssize_t n = ::read(0, buf, sizeof(buf));
        if (n <= 0) {
          return 0;
        }
        if (!binutil::write_all(fd, std::string_view(buf, static_cast<size_t>(n)))) {
          return 1;
        }
      }
      if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n <= 0) {
          return 0;
        }
        if (!binutil::write_all(1, std::string_view(buf, static_cast<size_t>(n)))) {
          return 1;
        }
      }
    }
  }

  int run(const Options& opt) const {
    int type = opt.udp ? SOCK_DGRAM : SOCK_STREAM;
    int fd = socket(AF_INET, type, 0);
    if (fd < 0) {
      std::println(stderr, "nc: socket failed");
      return 1;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(opt.port);

    if (opt.listen) {
      int yes = 1;
      (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
      if (opt.host != nullptr) {
        uint32_t ip = 0;
        if (inet_ptoa(opt.host, &ip) != 1) {
          std::println(stderr, "nc: bad address");
          close(fd);
          return 1;
        }
        addr.sin_addr.s_addr = htonl(ip);
      } else {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
      }
      if (opt.local_port != 0) {
        addr.sin_port = htons(opt.local_port);
      }
      if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::println(stderr, "nc: bind failed");
        close(fd);
        return 1;
      }
      if (!opt.udp) {
        if (listen(fd, 1) != 0) {
          std::println(stderr, "nc: listen failed");
          close(fd);
          return 1;
        }
        sockaddr_in peer{};
        socklen_t plen = sizeof(peer);
        int cfd = accept(fd, reinterpret_cast<sockaddr*>(&peer), &plen);
        close(fd);
        if (cfd < 0) {
          std::println(stderr, "nc: accept failed");
          return 1;
        }
        int rc = pump(cfd);
        close(cfd);
        return rc;
      }
      /* UDP listen: recvfrom then optionally reply. */
      return pump(fd);
    }

    uint32_t ip = 0;
    if (inet_ptoa(opt.host, &ip) != 1) {
      std::println(stderr, "nc: bad address '{}'", opt.host);
      close(fd);
      return 1;
    }
    addr.sin_addr.s_addr = htonl(ip);
    if (opt.local_port != 0) {
      sockaddr_in local{};
      local.sin_family = AF_INET;
      local.sin_port = htons(opt.local_port);
      local.sin_addr.s_addr = htonl(INADDR_ANY);
      if (bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
        std::println(stderr, "nc: bind failed");
        close(fd);
        return 1;
      }
    }
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      std::println(stderr, "nc: connect failed");
      close(fd);
      return 1;
    }
    int rc = pump(fd);
    close(fd);
    return rc;
  }
};

}  // namespace

int main(int argc, char** argv) {
  auto opt = Netcat::parse(argc, argv);
  if (!opt) {
    return 1;
  }
  return Netcat{}.run(*opt);
}
