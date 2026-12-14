/*
 * /sbin/wifi — associate wlan0 with a WPA2-PSK network.
 *
 * Usage:
 *   wifi                 # read /etc/wifi.conf (ssid= / psk=)
 *   wifi <ssid> <psk>    # join the given network
 *   wifi status          # remind how to inspect the interface
 */
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

#include <davecc_daveos_syscalls.h>

namespace {

bool read_conf(char* ssid, size_t ssid_len, char* psk, size_t psk_len) {
  int fd = open("/etc/wifi.conf", O_RDONLY);
  if (fd < 0) {
    return false;
  }
  char buf[512]{};
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) {
    return false;
  }
  buf[n] = '\0';
  auto take = [](const char* key, char* out, size_t out_len, const char* text) {
    const char* p = std::strstr(text, key);
    if (p == nullptr) {
      return false;
    }
    p += std::strlen(key);
    size_t i = 0;
    while (p[i] != '\0' && p[i] != '\n' && p[i] != '\r' && i + 1 < out_len) {
      out[i] = p[i];
      ++i;
    }
    out[i] = '\0';
    return i > 0;
  };
  return take("ssid=", ssid, ssid_len, buf) && take("psk=", psk, psk_len, buf);
}

int do_join(const char* ssid, const char* psk) {
  if (daveos_wlan_join(ssid, psk) != 0) {
    std::printf("wifi: join failed errno=%d\n", errno);
    return 1;
  }
  std::printf("wifi: associated to '%s'\n", ssid);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 2 && std::strcmp(argv[1], "status") == 0) {
    std::printf("wifi: use /sbin/ifconfig wlan0\n");
    return 0;
  }
  char ssid[33]{};
  char psk[64]{};
  if (argc >= 3) {
    std::snprintf(ssid, sizeof(ssid), "%s", argv[1]);
    std::snprintf(psk, sizeof(psk), "%s", argv[2]);
  } else if (!read_conf(ssid, sizeof(ssid), psk, sizeof(psk))) {
    std::printf("usage: wifi [<ssid> <psk>]\n");
    std::printf("  or put ssid= and psk= in /etc/wifi.conf\n");
    return 1;
  }
  return do_join(ssid, psk);
}
