/*
 * /bin/uptime — tell how long the system has been running.
 *
 * Reads /proc/uptime and /proc/loadavg.
 */
#include "line_io.h"

#include <time.h>

#include <charconv>
#include <cstdlib>
#include <cstring>
#include <system_error>
#include <print>
#include <string>
#include <string_view>

namespace {

class Uptime {
 public:
  static void usage() { std::println(stderr, "usage: uptime"); }

  static std::string format_uptime(double secs) {
    auto total = static_cast<unsigned long long>(secs);
    unsigned long long days = total / 86400;
    total %= 86400;
    unsigned long long hours = total / 3600;
    total %= 3600;
    unsigned long long mins = total / 60;
    std::string out = "up ";
    if (days > 0) {
      out += std::format("{} day{}, ", days, days == 1 ? "" : "s");
    }
    if (hours > 0) {
      out += std::format("{}, ", std::format("{:02}:{:02}", hours, mins));
    } else {
      out += std::format("{} min", mins);
    }
    return out;
  }

  int run(int argc, char** argv) const {
    for (int i = 1; i < argc; i++) {
      if (std::strcmp(argv[i], "-h") == 0 ||
          std::strcmp(argv[i], "--help") == 0) {
        usage();
        return 0;
      }
    }

    char nowbuf[64] = "?";
    timespec ts{};
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
      tm broken{};
      time_t sec = ts.tv_sec;
      if (localtime_r(&sec, &broken) != nullptr) {
        strftime(nowbuf, sizeof(nowbuf), "%H:%M:%S", &broken);
      }
    }

    double up = 0;
    auto fd = binutil::open_input("/proc/uptime");
    if (fd) {
      char buf[128];
      ssize_t n = ::read(*fd, buf, sizeof(buf) - 1);
      binutil::close_input(*fd);
      if (n > 0) {
        buf[n] = '\0';
        std::from_chars(buf, buf + n, up);
      }
    } else {
      timespec mono{};
      if (clock_gettime(CLOCK_MONOTONIC, &mono) == 0) {
        up = static_cast<double>(mono.tv_sec) +
             static_cast<double>(mono.tv_nsec) / 1e9;
      }
    }

    double load[3] = {0, 0, 0};
    auto lfd = binutil::open_input("/proc/loadavg");
    if (lfd) {
      char buf[128];
      ssize_t n = ::read(*lfd, buf, sizeof(buf) - 1);
      binutil::close_input(*lfd);
      if (n > 0) {
        buf[n] = '\0';
        const char* p = buf;
        for (double& slot : load) {
          auto r = std::from_chars(p, buf + n, slot);
          if (r.ec != std::errc{}) {
            break;
          }
          p = r.ptr;
          while (*p == ' ') {
            p++;
          }
        }
      }
    }

    int users = 1;
    std::println(" {} {},  {} user,  load average: {:.2f}, {:.2f}, {:.2f}",
                 nowbuf, format_uptime(up), users, load[0], load[1], load[2]);
    return 0;
  }
};

}  // namespace

int main(int argc, char** argv) { return Uptime{}.run(argc, argv); }
