/*
 * /bin/ifconfig — list network interfaces from /sys/class/net (no IP yet).
 *
 * Usage: ifconfig [name]
 */
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <vector>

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

void print_iface(std::string_view name) {
  std::string addr_path =
      std::format("{}/{}/address", k_net_class, name);
  std::string mac = read_file(addr_path);
  if (mac.empty()) {
    mac = "00:00:00:00:00:00";
  }
  /* Linux-ish stub: flags/MTU/IP come later with the stack. */
  std::println("{}: flags=0<>  mtu 1500", name);
  std::println("        ether {}", mac);
  std::println("        inet (none)");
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
    std::println("ifconfig: no interfaces (insmod virtio_net.ko?)");
    return true;
  }
  for (const std::string& name : names) {
    print_iface(name);
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 2 && (std::strcmp(argv[1], "-h") == 0 ||
                    std::strcmp(argv[1], "--help") == 0)) {
    std::println("usage: ifconfig [name]");
    return 0;
  }
  if (argc >= 2) {
    std::string path = std::format("{}/{}/address", k_net_class, argv[1]);
    if (read_file(path).empty()) {
      std::fprintf(stderr, "ifconfig: %s: no such interface\n", argv[1]);
      return 1;
    }
    print_iface(argv[1]);
    return 0;
  }
  return list_all() ? 0 : 1;
}
