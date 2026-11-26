/*
 * /bin/netstat — list AF_INET TCP/UDP sockets.
 *
 * Usage:
 *   netstat [-a|-l] [-t] [-u] [-n]
 *
 * Default: established TCP (+ connected UDP). -a all, -l listening only.
 * -t / -u filter by protocol. -n is accepted (addresses are always numeric).
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <print>
#include <string>
#include <string_view>

#include <davecc_daveos_syscalls.h>

namespace {

constexpr int kMaxSocks = 128;

enum class Filter {
  Default, /* established / connected */
  All,
  Listen,
};

const char* tcp_state_name(unsigned state) {
  switch (state) {
    case 0:
      return "CLOSED";
    case 1:
      return "LISTEN";
    case 2:
      return "SYN_SENT";
    case 3:
      return "SYN_RECV";
    case 4:
      return "ESTABLISHED";
    case 5:
      return "FIN_WAIT1";
    case 6:
      return "FIN_WAIT2";
    case 7:
      return "CLOSE_WAIT";
    case 8:
      return "LAST_ACK";
    case 9:
      return "TIME_WAIT";
    default:
      return "?";
  }
}

std::string format_endpoint(unsigned addr, unsigned short port) {
  char ip[INET_ADDRSTRLEN]{};
  if (inet_atop(addr, ip, sizeof(ip)) == nullptr) {
    std::snprintf(ip, sizeof(ip), "?");
  }
  char buf[64];
  if (addr == 0 && port == 0) {
    std::snprintf(buf, sizeof(buf), "*:*");
  } else if (addr == 0) {
    std::snprintf(buf, sizeof(buf), "*:%u", static_cast<unsigned>(port));
  } else {
    std::snprintf(buf, sizeof(buf), "%s:%u", ip, static_cast<unsigned>(port));
  }
  return buf;
}

bool want_row(const daveos_sockinfo& s, Filter filter, bool want_tcp,
              bool want_udp) {
  if (s.proto == DAVEOS_NETSTAT_TCP && !want_tcp) {
    return false;
  }
  if (s.proto == DAVEOS_NETSTAT_UDP && !want_udp) {
    return false;
  }
  if (s.proto == DAVEOS_NETSTAT_TCP) {
    bool listen = s.state == 1; /* LISTEN */
    bool established = s.state == 4;
    if (filter == Filter::Listen) {
      return listen;
    }
    if (filter == Filter::Default) {
      return established;
    }
    return true;
  }
  if (s.proto == DAVEOS_NETSTAT_UDP) {
    if (filter == Filter::Listen) {
      /* Bound UDP is "listening" for datagrams. */
      return true;
    }
    if (filter == Filter::Default) {
      return s.state == 1; /* connected */
    }
    return true;
  }
  return false;
}

void usage() {
  std::println("usage: netstat [-a|-l] [-t] [-u] [-n]");
  std::println("  -a   all sockets");
  std::println("  -l   listening sockets only");
  std::println("  -t   TCP only");
  std::println("  -u   UDP only");
  std::println("  -n   numeric (always on)");
}

}  // namespace

int main(int argc, char** argv) {
  Filter filter = Filter::Default;
  bool want_tcp = false;
  bool want_udp = false;

  for (int i = 1; i < argc; i++) {
    std::string_view a = argv[i];
    if (a == "-h" || a == "--help") {
      usage();
      return 0;
    }
    if (a.size() >= 2 && a[0] == '-' && a[1] != '-') {
      for (size_t k = 1; k < a.size(); k++) {
        switch (a[k]) {
          case 'a':
            filter = Filter::All;
            break;
          case 'l':
            filter = Filter::Listen;
            break;
          case 't':
            want_tcp = true;
            break;
          case 'u':
            want_udp = true;
            break;
          case 'n':
            break;
          default:
            std::println(stderr, "netstat: bad option -{}", a[k]);
            usage();
            return 1;
        }
      }
      continue;
    }
    std::println(stderr, "netstat: unexpected argument {}", a);
    usage();
    return 1;
  }
  if (!want_tcp && !want_udp) {
    want_tcp = true;
    want_udp = true;
  }

  daveos_sockinfo rows[kMaxSocks];
  int n = daveos_netstat(rows, kMaxSocks);
  if (n < 0) {
    std::println(stderr, "netstat: failed");
    return 1;
  }

  std::println("{:<5} {:<22} {:<22} {}", "Proto", "Local Address",
               "Foreign Address", "State");
  for (int i = 0; i < n; i++) {
    const daveos_sockinfo& s = rows[i];
    if (!want_row(s, filter, want_tcp, want_udp)) {
      continue;
    }
    const char* proto = s.proto == DAVEOS_NETSTAT_TCP
                            ? "tcp"
                            : (s.proto == DAVEOS_NETSTAT_UDP ? "udp" : "?");
    std::string local = format_endpoint(s.local_addr, s.local_port);
    std::string remote = format_endpoint(s.remote_addr, s.remote_port);
    const char* state = "";
    if (s.proto == DAVEOS_NETSTAT_TCP) {
      state = tcp_state_name(s.state);
    } else if (s.state == 1) {
      state = "CONNECTED";
    }
    std::println("{:<5} {:<22} {:<22} {}", proto, local, remote, state);
  }
  return 0;
}
