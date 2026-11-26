/*
 * /bin/date — print the current date and time.
 *
 *   date [-u] [+FORMAT]
 *
 * Default format matches common Unix date(1) output.
 */
#include <time.h>

#include <cstdio>
#include <cstring>
#include <print>

namespace {

void usage() {
  std::println(stderr, "usage: date [-u] [+FORMAT]");
}

}  // namespace

int main(int argc, char** argv) {
  bool utc = false;
  const char* fmt = "%a %b %e %H:%M:%S %Z %Y";

  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "-u") == 0 ||
        std::strcmp(argv[i], "--utc") == 0 ||
        std::strcmp(argv[i], "--universal") == 0) {
      utc = true;
      continue;
    }
    if (std::strcmp(argv[i], "-h") == 0 ||
        std::strcmp(argv[i], "--help") == 0) {
      usage();
      return 0;
    }
    if (argv[i][0] == '+') {
      fmt = argv[i] + 1;
      continue;
    }
    std::println(stderr, "date: invalid argument '{}'", argv[i]);
    usage();
    return 1;
  }

  timespec ts{};
  if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
    std::perror("date");
    return 1;
  }
  time_t sec = ts.tv_sec;
  tm broken{};
  if (utc) {
    if (gmtime_r(&sec, &broken) == nullptr) {
      std::perror("date");
      return 1;
    }
  } else if (localtime_r(&sec, &broken) == nullptr) {
    std::perror("date");
    return 1;
  }

  char buf[256];
  if (strftime(buf, sizeof(buf), fmt, &broken) == 0) {
    std::fprintf(stderr, "date: format failed\n");
    return 1;
  }
  std::println("{}", buf);
  return 0;
}
