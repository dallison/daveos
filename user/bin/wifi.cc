/*
 * /sbin/wifi — associate wlan0 with a WPA2-PSK network.
 *
 * Usage:
 *   wifi                 # read /etc/wifi.conf (ssid= / psk=)
 *   wifi <ssid> <psk>    # join the given network
 *   wifi --stay          # join from /etc/wifi.conf, then wait to be killed
 *   wifi status          # remind how to inspect the interface
 *
 * FlightDirector runs `wifi --stay`. The process has to keep running so
 * `flight stop network` has something to stop; a later start joins again.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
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

void stay_until_killed() {
  for (;;) {
    pause();
  }
}

int main(int argc, char** argv) {
  int arg = 1;
  bool stay = false;
  if (argc >= 2 && std::strcmp(argv[1], "--stay") == 0) {
    stay = true;
    arg = 2;
  }
  if (argc > arg && std::strcmp(argv[arg], "status") == 0) {
    std::printf("wifi: use /sbin/ifconfig wlan0\n");
    return 0;
  }
  char ssid[33]{};
  char psk[64]{};
  if (argc >= arg + 2) {
    std::snprintf(ssid, sizeof(ssid), "%s", argv[arg]);
    std::snprintf(psk, sizeof(psk), "%s", argv[arg + 1]);
  } else if (!read_conf(ssid, sizeof(ssid), psk, sizeof(psk))) {
    std::printf("usage: wifi [--stay] [<ssid> <psk>]\n");
    std::printf("  or put ssid= and psk= in /etc/wifi.conf\n");
    return 1;
  }
  int rc = 1;
  do {
    rc = do_join(ssid, psk);
    if (rc == 0 || !stay) {
      break;
    }
    /* Firmware bring-up runs after login; retry until the chip is up. */
    sleep(2);
  } while (stay);
  if (stay) {
    /* A failed join still holds the subsystem online. Stop and start to
     * read /etc/wifi.conf again. */
    stay_until_killed();
  }
  return rc;
}
