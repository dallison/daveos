/*
 * /sbin/ifconfig — show/set IPv4 on /sys/class/net interfaces.
 *
 * Usage:
 *   ifconfig
 *   ifconfig <name>
 *   ifconfig <name> <addr> [netmask <mask>] [gateway <gw>]
 *   ifconfig <name> <ipv6> [prefix <len>] [gateway <ipv6>]
 */
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <vector>

#include <davecc_daveos_syscalls.h>

namespace {

constexpr const char* k_net_class = "/sys/class/net";

std::string read_file(const std::string& path) {
  int fd = open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    return {};
  }
  char buf[128];
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) {
    return {};
  }
  while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
    n--;
  }
  buf[n] = '\0';
  return std::string(buf, static_cast<size_t>(n));
}

bool parse_ipv4(const char* s, unsigned* out) {
  uint32_t addr = 0;
  if (inet_ptoa(s, &addr) != 1) {
    return false;
  }
  *out = addr;
  return true;
}

std::string format_ipv4(unsigned v) {
  char text[INET_ADDRSTRLEN]{};
  if (inet_atop(v, text, sizeof(text)) == nullptr) {
    return "?";
  }
  return text;
}

std::string format_flags(unsigned flags) {
  static constexpr struct {
    unsigned bit;
    const char* name;
  } kNames[] = {
      {IFF_UP, "UP"},
      {IFF_BROADCAST, "BROADCAST"},
      {IFF_LOOPBACK, "LOOPBACK"},
      {IFF_POINTOPOINT, "POINTOPOINT"},
      {IFF_RUNNING, "RUNNING"},
      {IFF_MULTICAST, "MULTICAST"},
  };
  std::string names;
  for (const auto& n : kNames) {
    if ((flags & n.bit) == 0) {
      continue;
    }
    if (!names.empty()) {
      names.push_back(',');
    }
    names += n.name;
  }
  return std::format("{:x}<{}>", flags, names);
}

void print_iface(std::string_view name) {
  std::string addr_path = std::format("{}/{}/address", k_net_class, name);
  std::string mac = read_file(addr_path);
  if (mac.empty()) {
    mac = "00:00:00:00:00:00";
  }

  struct daveos_netif nif{};
  std::snprintf(nif.name, sizeof(nif.name), "%.*s",
                static_cast<int>(name.size()), name.data());
  bool const got = ::daveos_netif(DAVEOS_NETIF_GET, &nif) == 0;
  bool const have_ip = got && nif.addr != 0;
  unsigned const flags = got ? nif.flags : 0u;

  std::println("{}: flags={}  mtu 1500", name, format_flags(flags));
  std::println("        ether {}", mac);
  if (have_ip) {
    std::println("        inet {}  netmask {}", format_ipv4(nif.addr),
                 format_ipv4(nif.netmask));
    if (nif.gateway != 0) {
      std::println("        gateway {}", format_ipv4(nif.gateway));
    }
  } else {
    std::println("        inet (none)");
  }
  struct daveos_netif6 n6{};
  std::snprintf(n6.name, sizeof(n6.name), "%.*s",
                static_cast<int>(name.size()), name.data());
  if (::daveos_netif6(DAVEOS_NETIF_GET, &n6) == 0 && (n6.flags & 1u) != 0) {
    char text[INET6_ADDRSTRLEN]{};
    if (inet_ntop(AF_INET6, n6.addr, text, sizeof(text)) != nullptr) {
      std::println("        inet6 {}  prefixlen {}", text, n6.prefix_len);
    }
    bool gw = false;
    for (unsigned char b : n6.gateway) {
      if (b != 0) {
        gw = true;
      }
    }
    if (gw && inet_ntop(AF_INET6, n6.gateway, text, sizeof(text)) != nullptr) {
      std::println("        gateway {}", text);
    }
  }
}

bool list_all() {
  DIR* dir = opendir(k_net_class);
  if (dir == nullptr) {
    std::fprintf(stderr, "ifconfig: cannot open %s\n", k_net_class);
    return false;
  }
  std::vector<std::string> names;
  while (struct dirent* dent = readdir(dir)) {
    if (dent->d_name[0] == '.') {
      continue;
    }
    names.emplace_back(dent->d_name);
  }
  closedir(dir);
  if (names.empty()) {
    std::println("ifconfig: no network interfaces");
    return true;
  }
  for (const std::string& name : names) {
    print_iface(name);
  }
  return true;
}

bool iface_exists(const char* name) {
  std::string path = std::format("{}/{}/address", k_net_class, name);
  return !read_file(path).empty();
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 2 && (std::strcmp(argv[1], "-h") == 0 ||
                    std::strcmp(argv[1], "--help") == 0)) {
    std::println(
        "usage: ifconfig [<name> [<addr> [netmask <mask>] [gateway <gw>]]]");
    return 0;
  }
  if (argc < 2) {
    return list_all() ? 0 : 1;
  }
  const char* name = argv[1];
  if (!iface_exists(name)) {
    std::fprintf(stderr, "ifconfig: %s: no such interface\n", name);
    return 1;
  }
  if (argc == 2) {
    print_iface(name);
    return 0;
  }

  if (std::strchr(argv[2], ':') != nullptr) {
    struct daveos_netif6 n6{};
    std::snprintf(n6.name, sizeof(n6.name), "%s", name);
    if (inet_pton(AF_INET6, argv[2], n6.addr) != 1) {
      std::fprintf(stderr, "ifconfig: bad address '%s'\n", argv[2]);
      return 1;
    }
    n6.prefix_len = 64;
    n6.flags = 1;
    for (int i = 3; i + 1 < argc; i += 2) {
      if (std::strcmp(argv[i], "prefix") == 0) {
        n6.prefix_len = static_cast<unsigned>(std::atoi(argv[i + 1]));
      } else if (std::strcmp(argv[i], "gateway") == 0) {
        if (inet_pton(AF_INET6, argv[i + 1], n6.gateway) != 1) {
          std::fprintf(stderr, "ifconfig: bad gateway '%s'\n", argv[i + 1]);
          return 1;
        }
      } else {
        std::fprintf(stderr, "ifconfig: unknown keyword '%s'\n", argv[i]);
        return 1;
      }
    }
    if (::daveos_netif6(DAVEOS_NETIF_SET, &n6) != 0) {
      std::fprintf(stderr, "ifconfig: set failed\n");
      return 1;
    }
    print_iface(name);
    return 0;
  }

  struct daveos_netif nif{};
  std::snprintf(nif.name, sizeof(nif.name), "%s", name);
  unsigned addr = 0;
  if (!parse_ipv4(argv[2], &addr)) {
    std::fprintf(stderr, "ifconfig: bad address '%s'\n", argv[2]);
    return 1;
  }
  nif.addr = addr;
  nif.netmask = 0xffffff00u; /* default /24 */
  nif.gateway = 0;
  nif.flags = 1;

  for (int i = 3; i + 1 < argc; i += 2) {
    unsigned v = 0;
    if (!parse_ipv4(argv[i + 1], &v)) {
      std::fprintf(stderr, "ifconfig: bad value '%s'\n", argv[i + 1]);
      return 1;
    }
    if (std::strcmp(argv[i], "netmask") == 0) {
      nif.netmask = v;
    } else if (std::strcmp(argv[i], "gateway") == 0) {
      nif.gateway = v;
    } else {
      std::fprintf(stderr, "ifconfig: unknown keyword '%s'\n", argv[i]);
      return 1;
    }
  }

  if (::daveos_netif(DAVEOS_NETIF_SET, &nif) != 0) {
    std::fprintf(stderr, "ifconfig: set failed\n");
    return 1;
  }
  print_iface(name);
  return 0;
}
