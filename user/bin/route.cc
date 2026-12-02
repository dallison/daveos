/*
 * /sbin/route — show IPv4 routes derived from interface config.
 *
 * Usage: route
 *
 * Display-only: connected subnet (U) and default gateway (UG) per iface.
 * Gateways are set via ifconfig / dhcp.
 */
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <unistd.h>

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

std::string format_ipv4(unsigned v) {
  char text[INET_ADDRSTRLEN]{};
  if (inet_atop(v, text, sizeof(text)) == nullptr) {
    return "?";
  }
  return text;
}

void print_routes(std::string_view name) {
  struct daveos_netif nif{};
  std::snprintf(nif.name, sizeof(nif.name), "%.*s",
                static_cast<int>(name.size()), name.data());
  if (daveos_netif(DAVEOS_NETIF_GET, &nif) != 0 || (nif.flags & 1u) == 0 ||
      nif.addr == 0) {
    return;
  }
  unsigned dest = nif.addr & nif.netmask;
  std::println("{:<15} {:<15} {:<15} {:<5} {}", format_ipv4(dest), "0.0.0.0",
               format_ipv4(nif.netmask), "U", name);
  if (nif.gateway != 0) {
    std::println("{:<15} {:<15} {:<15} {:<5} {}", "0.0.0.0",
                 format_ipv4(nif.gateway), "0.0.0.0", "UG", name);
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 2 && (std::strcmp(argv[1], "-h") == 0 ||
                    std::strcmp(argv[1], "--help") == 0)) {
    std::println("usage: route");
    return 0;
  }
  if (argc > 1) {
    std::println(stderr, "route: unexpected argument (display-only)");
    return 1;
  }

  DIR* dir = opendir(k_net_class);
  if (dir == nullptr) {
    std::println(stderr, "route: cannot open {}", k_net_class);
    return 1;
  }
  std::vector<std::string> names;
  while (struct dirent* dent = readdir(dir)) {
    if (dent->d_name[0] == '.') {
      continue;
    }
    if (read_file(std::format("{}/{}/address", k_net_class, dent->d_name))
            .empty()) {
      continue;
    }
    names.emplace_back(dent->d_name);
  }
  closedir(dir);

  std::println("{:<15} {:<15} {:<15} {:<5} {}", "Destination", "Gateway",
               "Genmask", "Flags", "Iface");
  for (const std::string& name : names) {
    print_routes(name);
  }
  return 0;
}
