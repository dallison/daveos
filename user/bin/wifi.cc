/*
 * /sbin/wifi — associate wlan0 with a WPA2-PSK network.
 *
 * Usage:
 *   wifi                 # join default= from /etc/wifi.conf
 *   wifi <name>          # join the named [/etc/wifi.conf] section
 *   wifi <ssid> <psk>    # join the given network
 *   wifi list            # list named networks
 *   wifi --stay          # join from /etc/wifi.conf, then wait to be killed
 *   wifi status          # remind how to inspect the interface
 *
 * FlightDirector runs `wifi --stay`. The process has to keep running so
 * `flight stop network` has something to stop; a later start joins again.
 */
#include "adastra_notify.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

#include <davecc_daveos_syscalls.h>

namespace {

constexpr size_t kConfCap = 2048;
constexpr size_t kNameCap = 32;
constexpr size_t kSsidCap = 33;
constexpr size_t kPskCap = 64;
constexpr size_t kMaxNets = 8;

struct WifiNet {
  char name[kNameCap]{};
  char ssid[kSsidCap]{};
  char psk[kPskCap]{};
};

struct WifiConf {
  char default_name[kNameCap]{};
  WifiNet nets[kMaxNets]{};
  size_t nnets = 0;
  char legacy_ssid[kSsidCap]{};
  char legacy_psk[kPskCap]{};
};

void trim_copy(char* out, size_t out_len, const char* begin, const char* end) {
  while (begin < end && (*begin == ' ' || *begin == '\t')) {
    ++begin;
  }
  while (end > begin && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) {
    --end;
  }
  size_t n = static_cast<size_t>(end - begin);
  if (n + 1 > out_len) {
    n = out_len - 1;
  }
  std::memcpy(out, begin, n);
  out[n] = '\0';
}

bool parse_conf(const char* text, WifiConf* conf) {
  WifiNet* cur = nullptr;
  const char* p = text;
  while (*p != '\0') {
    const char* line = p;
    while (*p != '\0' && *p != '\n') {
      ++p;
    }
    const char* end = p;
    if (*p == '\n') {
      ++p;
    }
    while (line < end && (*line == ' ' || *line == '\t')) {
      ++line;
    }
    if (line >= end || *line == '#') {
      continue;
    }
    if (*line == '[') {
      const char* close = line + 1;
      while (close < end && *close != ']') {
        ++close;
      }
      if (close >= end || conf->nnets >= kMaxNets) {
        continue;
      }
      cur = &conf->nets[conf->nnets++];
      trim_copy(cur->name, sizeof(cur->name), line + 1, close);
      continue;
    }
    const char* eq = line;
    while (eq < end && *eq != '=') {
      ++eq;
    }
    if (eq >= end) {
      continue;
    }
    char key[16]{};
    trim_copy(key, sizeof(key), line, eq);
    char value[kPskCap]{};
    trim_copy(value, sizeof(value), eq + 1, end);
    if (std::strcmp(key, "default") == 0) {
      std::snprintf(conf->default_name, sizeof(conf->default_name), "%s", value);
    } else if (std::strcmp(key, "ssid") == 0) {
      if (cur != nullptr) {
        std::snprintf(cur->ssid, sizeof(cur->ssid), "%s", value);
      } else {
        std::snprintf(conf->legacy_ssid, sizeof(conf->legacy_ssid), "%s", value);
      }
    } else if (std::strcmp(key, "psk") == 0) {
      if (cur != nullptr) {
        std::snprintf(cur->psk, sizeof(cur->psk), "%s", value);
      } else {
        std::snprintf(conf->legacy_psk, sizeof(conf->legacy_psk), "%s", value);
      }
    }
  }
  return conf->nnets > 0 ||
         (conf->legacy_ssid[0] != '\0' && conf->legacy_psk[0] != '\0');
}

bool load_conf(WifiConf* conf) {
  int fd = open("/etc/wifi.conf", O_RDONLY);
  if (fd < 0) {
    return false;
  }
  char buf[kConfCap]{};
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) {
    return false;
  }
  buf[n] = '\0';
  return parse_conf(buf, conf);
}

const WifiNet* find_net(const WifiConf& conf, const char* name) {
  if (name == nullptr || name[0] == '\0') {
    return nullptr;
  }
  for (size_t i = 0; i < conf.nnets; i++) {
    if (std::strcmp(conf.nets[i].name, name) == 0) {
      return &conf.nets[i];
    }
  }
  return nullptr;
}

bool creds_ok(const char* ssid, const char* psk) {
  return ssid != nullptr && psk != nullptr && ssid[0] != '\0' &&
         psk[0] != '\0' && std::strcmp(ssid, "CHANGE_ME") != 0 &&
         std::strcmp(psk, "CHANGE_ME") != 0;
}

bool resolve_conf(const WifiConf& conf, const char* name, char* ssid,
                  size_t ssid_len, char* psk, size_t psk_len) {
  const char* want = name;
  if (want == nullptr || want[0] == '\0') {
    want = conf.default_name;
  }
  if (want != nullptr && want[0] != '\0') {
    const WifiNet* net = find_net(conf, want);
    if (net == nullptr || !creds_ok(net->ssid, net->psk)) {
      return false;
    }
    std::snprintf(ssid, ssid_len, "%s", net->ssid);
    std::snprintf(psk, psk_len, "%s", net->psk);
    return true;
  }
  if (conf.nnets == 1 && creds_ok(conf.nets[0].ssid, conf.nets[0].psk)) {
    std::snprintf(ssid, ssid_len, "%s", conf.nets[0].ssid);
    std::snprintf(psk, psk_len, "%s", conf.nets[0].psk);
    return true;
  }
  if (!creds_ok(conf.legacy_ssid, conf.legacy_psk)) {
    return false;
  }
  std::snprintf(ssid, ssid_len, "%s", conf.legacy_ssid);
  std::snprintf(psk, psk_len, "%s", conf.legacy_psk);
  return true;
}

void list_nets(const WifiConf& conf) {
  if (conf.nnets == 0) {
    if (creds_ok(conf.legacy_ssid, conf.legacy_psk)) {
      std::printf("wifi: %s\n", conf.legacy_ssid);
    } else {
      std::printf("wifi: no named networks in /etc/wifi.conf\n");
    }
    return;
  }
  for (size_t i = 0; i < conf.nnets; i++) {
    const char* mark =
        (conf.default_name[0] != '\0' &&
         std::strcmp(conf.nets[i].name, conf.default_name) == 0)
            ? " (default)"
            : "";
    std::printf("wifi: %s ssid=%s%s\n", conf.nets[i].name, conf.nets[i].ssid,
                mark);
  }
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

[[noreturn]] void stay_until_killed() {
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

  WifiConf conf{};
  const bool have_conf = load_conf(&conf);
  if (argc > arg && std::strcmp(argv[arg], "list") == 0) {
    if (!have_conf) {
      std::printf("wifi: cannot read /etc/wifi.conf\n");
      return 1;
    }
    list_nets(conf);
    return 0;
  }

  char ssid[kSsidCap]{};
  char psk[kPskCap]{};
  if (argc >= arg + 2) {
    std::snprintf(ssid, sizeof(ssid), "%s", argv[arg]);
    std::snprintf(psk, sizeof(psk), "%s", argv[arg + 1]);
  } else if (argc == arg + 1) {
    if (!have_conf ||
        !resolve_conf(conf, argv[arg], ssid, sizeof(ssid), psk, sizeof(psk))) {
      std::printf("wifi: unknown network '%s'\n", argv[arg]);
      std::printf("usage: wifi [--stay] [list|<name>|<ssid> <psk>]\n");
      return 1;
    }
  } else if (!have_conf ||
             !resolve_conf(conf, nullptr, ssid, sizeof(ssid), psk,
                           sizeof(psk))) {
    if (stay) {
      std::printf("wifi: no configured default; skipping auto-join\n");
      adastra_notify_ready();
      stay_until_killed();
    }
    std::printf("usage: wifi [--stay] [list|<name>|<ssid> <psk>]\n");
    std::printf("  or put default= and named [networks] in /etc/wifi.conf\n");
    return 1;
  }

  // Association is asynchronous with respect to boot; the AP may be absent.
  if (stay) adastra_notify_ready();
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
